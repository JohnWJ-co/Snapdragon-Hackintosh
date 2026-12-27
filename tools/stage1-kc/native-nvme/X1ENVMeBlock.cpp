// Clean-room NVMe IOBlockStorageDevice for the Yoga Slim 7x (X1E80100), stage 2.2b.
// Written from the NVMe Base Specification and Apple IOStorageFamily headers; no Linux/Windows driver code.
//
// Safety: Hardware-enforced LBA write whitelist. On startup, the driver reads the GPT and searches for
// Apple APFS (7C3457EF-0000-11AA-AA11-00306543ECAC) and iSC (69646961-6700-11AA-AA11-00306543ECAC) partitions
// strictly inside the safe gap [X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST] (the free space you carved out for macOS,
// set per machine in config/machine.env and passed in by tools/stage1-kc/build-kc-x1e.sh).
// Only writes whose [lba, lba+nblks-1] fall 100% inside those Apple partitions are permitted; every other write
// (MBR/GPT/Windows/ESP/WINRE/etc.) is rejected with kIOReturnNotWritable. If the check fails, the disk stays RO.
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <IOKit/storage/IOStorageProtocolCharacteristics.h>
#include <kern/thread.h>
#include <libkern/OSByteOrder.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "../native-display/X1EPowerContract.h"
#include "../native-display/X1EBoardPower.h"
#include "x1e_nvme_pm_policy.h"
#include "X1EKlogRing.h"

extern "C" {
extern char x1e_klog_early[16384];
extern char * volatile x1e_klog_buf;
extern volatile uint32_t x1e_klog_cap;
extern volatile uint32_t x1e_klog_pos;
extern void (* volatile x1e_klog_flush_fn)(void);
extern "C" void x1e_klog_flush_now(void);
extern "C" void x1e_klog_sleep_entry(bool entering);
}

namespace {
constexpr uint64_t kEcamRootPort = 0x70000000ULL;   // PCIe segment 6, bus 0
constexpr uint64_t kEcamSSD = 0x70100000ULL;        // PCIe segment 6, bus 1, dev 0, fn 0
constexpr unsigned kAdminEntries = 16;
constexpr unsigned kIOEntries = 32;
constexpr uint16_t kIOQueueID = 1;
constexpr IOByteCount kPageSize = 4096;
constexpr IOByteCount kBounceBytes = 128 * 1024;    // 32 contiguous 4 KiB pages per NVMe read

// NVMe controller registers (NVMe Base Spec)
constexpr uint32_t kCAP = 0x00, kCC = 0x14, kCSTS = 0x1c;
constexpr uint32_t kAQA = 0x24, kASQ = 0x28, kACQ = 0x30;
constexpr uint32_t kCSTS_RDY = 1u, kCSTS_CFS = 2u;

struct SQE {
    uint32_t cdw0;
    uint32_t nsid;
    uint32_t cdw2, cdw3;
    uint64_t mptr;
    uint64_t prp1, prp2;
    uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
static_assert(sizeof(SQE) == 64, "SQE");

struct CQE {
    uint32_t dw0, dw1;
    uint16_t sqhd, sqid;
    uint16_t cid, status;
};
static_assert(sizeof(CQE) == 16, "CQE");

struct DMA {
    IOBufferMemoryDescriptor *md = nullptr;
    void *va = nullptr;
    uint64_t pa = 0;
    IOByteCount size = 0;

    bool alloc(IOByteCount bytes) {
        md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
            bytes, 0x0000FFFFFFFFF000ULL);
        if (!md) {
            return false;
        }
        va = md->getBytesNoCopy();
        IOByteCount seg_len = 0;
        pa = md->getPhysicalSegment(0, &seg_len, kIOMemoryMapperNone);
        if (!va || !pa || seg_len < bytes) {
            release();
            return false;
        }
        size = bytes;
        bzero(va, bytes);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)va, bytes);
        return true;
    }

    void release() {
        if (md) {
            md->release();
            md = nullptr;
        }
        va = nullptr;
        pa = 0;
        size = 0;
    }
};

struct Mapping {
    IOMemoryDescriptor *md = nullptr;
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;

    bool map_io(uint64_t pa, IOByteCount len) {
        md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
        if (!md) {
            return false;
        }
        map = md->createMappingInTask(kernel_task, 0, (IOOptionBits)kIOMapAnywhere | (IOOptionBits)kIOMapInhibitCache);
        if (!map) {
            release();
            return false;
        }
        base = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return base != nullptr;
    }

    uint32_t r32(uint32_t off) const { return *reinterpret_cast<volatile uint32_t *>(base + off); }
    uint16_t r16(uint32_t off) const { return *reinterpret_cast<volatile uint16_t *>(base + off); }
    void w32(uint32_t off, uint32_t v) const { *reinterpret_cast<volatile uint32_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    void w16(uint32_t off, uint16_t v) const { *reinterpret_cast<volatile uint16_t *>(base + off) = v; __builtin_arm_dsb(0xf); }
    uint64_t r64(uint32_t off) const { return (uint64_t)r32(off) | ((uint64_t)r32(off + 4) << 32); }
    void w64(uint32_t off, uint64_t v) const { w32(off, (uint32_t)v); w32(off + 4, (uint32_t)(v >> 32)); }

    void release() {
        if (map) { map->release(); map = nullptr; }
        if (md) { md->release(); md = nullptr; }
        base = nullptr;
    }
};

struct Queue {
    DMA sq, cq;
    unsigned entries = 0, tail = 0, head = 0;
    uint16_t phase = 1, qid = 0, next_cid = 1;

    void release() {
        sq.release();
        cq.release();
    }
};

void copy_trimmed(char *dst, size_t dst_cap, const uint8_t *src, size_t n) {
    size_t len = n;
    while (len && (src[len - 1] == ' ' || src[len - 1] == 0)) {
        len--;
    }
    if (len >= dst_cap) {
        len = dst_cap - 1;
    }
    for (size_t i = 0; i < len; i++) {
        dst[i] = (src[i] >= 0x20 && src[i] < 0x7f) ? (char)src[i] : '?';
    }
    dst[len] = 0;
}
} // namespace

class X1ENVMeBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(X1ENVMeBlock)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
    void free() override;

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
    UInt32 doGetFormatCapacities(UInt64 *capacities, UInt32 max) const override {
        if (capacities && max) {
            capacities[0] = blocks_ * block_size_;
        }
        return 1;
    }
    char *getVendorString() override { return vendor_; }
    char *getProductString() override { return product_; }
    char *getRevisionString() override { return revision_; }
    char *getAdditionalDeviceInfoString() override { return info_; }
    IOReturn reportBlockSize(UInt64 *size) override { *size = block_size_; return kIOReturnSuccess; }
    IOReturn reportEjectability(bool *ejectable) override { *ejectable = false; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *block) override { *block = blocks_ - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *present, bool *changed) override {
        *present = true;
        if (changed) {
            *changed = false;
        }
        return kIOReturnSuccess;
    }
    IOReturn reportRemovability(bool *removable) override { *removable = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *protect) override { *protect = !write_enabled_; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *enabled) override { *enabled = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return write_enabled_ ? kIOReturnSuccess : kIOReturnNotWritable; }
    IOReturn doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions) override;
    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                              IOStorageAttributes *attributes, IOStorageCompletion *completion) override;

private:
    Mapping bar_;
    uint32_t dstrd_ = 0;
    uint32_t timeout_ms_ = 5000;
    Queue admin_, io_;
    DMA bounce_, prp_list_;
    IOLock *io_lock_ = nullptr;
    UInt64 blocks_ = 0;
    UInt64 block_size_ = 512;
    uint64_t read_ops_ = 0;
    uint64_t write_ops_ = 0;
    struct WriteRange {
        uint64_t first_lba = 0;
        uint64_t last_lba = 0;
    };
    WriteRange write_ranges_[2] = {};
    unsigned write_range_count_ = 0;
    bool write_enabled_ = false;
    bool write_warned_ = false;
    char vendor_[16] = "WD";
    char product_[48] = "WD PC SN740";
    char revision_[16] = "1.0";
    char info_[4] = "";

    static void publishAfterBSD(void *arg, wait_result_t);
    static void logTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void panicFlushLog(void);
    void setup_klog_ring();
    void flush_klog(bool panic_ctx);
    bool write_klog_blocks_locked(uint32_t first, uint32_t count, bool fua);
    void keep_previous_klog();
    void set_klog_state(uint32_t state);
    void note_sleep_entry(bool entering);
    IOWorkLoop *log_wl_ = nullptr;
    IOTimerEventSource *log_timer_ = nullptr;
    uint8_t *klog_page_ = nullptr;
    uint32_t klog_seq_ = 0;
    uint32_t klog_last_pos_ = 0;
    bool klog_ready_ = false;
    bool klog_full_ = true;            // the next write covers the whole ring
    volatile uint32_t klog_state_ = x1eklog::kRunning;
    uint32_t klog_last_state_ = x1eklog::kRunning;
    uint32_t klog_sleeps_ = 0;
    uint64_t klog_since_ms_ = 0;       // when kEntering or kResumed began
    uint8_t *klog_prev_ = nullptr;     // the ring as the previous boot left it, header included
    uint8_t npss_ = 0;
    uint8_t sleep_ps_ = 0;
    uint8_t sleep_ps_non_op_ = 0;
    uint8_t cur_ps_ = 0;
    uint32_t sleep_ps_enlat_us_ = 0;
    uint32_t sleep_ps_exlat_us_ = 0;
    uint16_t sleep_ps_mw_ = 0;
    volatile uint32_t suspended_ = 0;
    volatile uint64_t sleep_ok_ = 0;
    volatile uint64_t wake_ok_ = 0;
    volatile uint64_t sleep_fail_ = 0;
    volatile uint64_t last_sleep_ms_ = 0;
    volatile uint64_t last_wake_ms_ = 0;
    int set_power_state_locked(uint8_t ps);
    static X1ENVMeBlock *s_instance_;
    friend void x1e_klog_flush_now(void);
    friend void x1e_klog_sleep_entry(bool);
    friend int x1eKlogSavedSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    friend int x1eNvmeSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    bool is_write_allowed(uint64_t lba, uint64_t nblks) const {
        if (!write_enabled_ || nblks == 0) {
            return false;
        }
        const uint64_t end = lba + nblks - 1;
        for (unsigned i = 0; i < write_range_count_; i++) {
            if (lba >= write_ranges_[i].first_lba && end <= write_ranges_[i].last_lba) {
                return true;
            }
        }
        return false;
    }
    bool wait_ready(bool ready);
    uint32_t doorbell(uint16_t qid, bool cq) const { return 0x1000u + (2u * qid + (cq ? 1u : 0u)) * (4u << dstrd_); }
    int submit(Queue &q, SQE cmd, uint32_t *dw0_out);
    bool adopt_controller();
    void discover_apfs_write_whitelist();
    int rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks, bool fua = false);
};

OSDefineMetaClassAndStructors(X1ENVMeBlock, IOBlockStorageDevice)

X1ENVMeBlock *X1ENVMeBlock::s_instance_ = nullptr;

namespace {
volatile uint32_t gNvmeSleepMode = 0u; /* 0=off, 1=flush+stop-timer, 2=flush+NVMe SetFeatures(PS3/PS4) */
volatile uint32_t gNvmeAspmSleep = 0u; /* 1=L1, 2=L1+L1SS */
volatile uint64_t gNvmeAspmOk = 0ULL;
x1e_board_pwr::PcieAspmState gNvmeAspmState = {};
bool gNvmeSysctlsRegistered = false;

static uint32_t nvmeMapRd32(void *ctx, uint32_t off)
{
    return static_cast<Mapping *>(ctx)->r32(off);
}
static void nvmeMapWr32(void *ctx, uint32_t off, uint32_t val)
{
    static_cast<Mapping *>(ctx)->w32(off, val);
}
static void nvmeDelayUs(void *, uint32_t us) { IODelay(us); }

static void nvmeAspmEnterSleep()
{
    const uint32_t mode = __atomic_load_n(&gNvmeAspmSleep, __ATOMIC_ACQUIRE);
    Mapping rp, ep;
    if (!rp.map_io(kEcamRootPort, 0x1000) || !ep.map_io(kEcamSSD, 0x1000)) {
        ep.release();
        rp.release();
        return;
    }
    x1e_board_pwr::MmioBus rpBus = { &rp, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
    x1e_board_pwr::MmioBus epBus = { &ep, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
    const uint32_t applied = x1e_board_pwr::pcieAspmEnterSleep(rpBus, epBus, mode, gNvmeAspmState);
    if (applied > 0u) {
        __atomic_add_fetch(&gNvmeAspmOk, 1ULL, __ATOMIC_RELAXED);
        IOLog("[x1e-nvme] ASPM enter (mode=%u applied=%u rp_cap=%#x ep_cap=%#x rp_l1ss=%#x ep_l1ss=%#x)\n",
              mode, applied, gNvmeAspmState.rp.lnkCap, gNvmeAspmState.ep.lnkCap,
              gNvmeAspmState.rp.l1ssCap, gNvmeAspmState.ep.l1ssCap);
    }
    ep.release();
    rp.release();
}

static void nvmeAspmExitSleep()
{
    if (!gNvmeAspmState.active)
        return;
    Mapping rp, ep;
    if (rp.map_io(kEcamRootPort, 0x1000) && ep.map_io(kEcamSSD, 0x1000)) {
        x1e_board_pwr::MmioBus rpBus = { &rp, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
        x1e_board_pwr::MmioBus epBus = { &ep, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
        x1e_board_pwr::pcieAspmExitSleep(rpBus, epBus, gNvmeAspmState);
        IOLog("[x1e-nvme] ASPM exit restored (rp_ctl=%#x ep_ctl=%#x)\n",
              gNvmeAspmState.rpSavedLnkCtl, gNvmeAspmState.epSavedLnkCtl);
    }
    ep.release();
    rp.release();
}

static uint64_t nvmeNowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}
} // namespace

static int x1eNvmeSleepModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&gNvmeSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (val < 0 || val > 2)
        return EINVAL;
    __atomic_store_n(&gNvmeSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}

int x1eNvmeSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    char buf[256] = {};
    X1ENVMeBlock *inst = X1ENVMeBlock::s_instance_;
    if (inst) {
        snprintf(buf, sizeof(buf),
                 "mode=%u npss=%u sleep_ps=%u(nops=%u,mw=%u,en=%uus,ex=%uus) cur_ps=%u susp=%u sleep_ok=%llu wake_ok=%llu fail=%llu last_sleep_ms=%llu last_wake_ms=%llu",
                 __atomic_load_n(&gNvmeSleepMode, __ATOMIC_ACQUIRE),
                 inst->npss_, inst->sleep_ps_, inst->sleep_ps_non_op_, inst->sleep_ps_mw_,
                 inst->sleep_ps_enlat_us_, inst->sleep_ps_exlat_us_, inst->cur_ps_,
                 __atomic_load_n(&inst->suspended_, __ATOMIC_ACQUIRE),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->sleep_ok_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->wake_ok_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->sleep_fail_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->last_sleep_ms_, __ATOMIC_RELAXED)),
                 static_cast<unsigned long long>(__atomic_load_n(&inst->last_wake_ms_, __ATOMIC_RELAXED)));
    } else {
        snprintf(buf, sizeof(buf), "not_ready");
    }
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvme_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvmeSleepModeSysctl, "I",
                  "X1E M3: NVMe sleep mode (0=off, 1=flush, 2=flush+SetFeatures PS3/PS4)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvme_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvmeSleepStatsSysctl, "A",
                  "X1E M3: NVMe sleep power-state telemetry");

static int x1eNvmeAspmSleepSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gNvmeAspmSleep, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gNvmeAspmSleep, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("[x1e-nvme] debug.x1e_nvme_aspm_sleep -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvme_aspm_sleep,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvmeAspmSleepSysctl, "I",
                  "X1E Campaign B2: NVMe PCIe ASPM in sleep (0=probe, 1=L1, 2=L1+L1SS)");

static int x1eNvmeAspmStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    x1e_board_pwr::PciePortCaps rp = {}, ep = {};
    Mapping mRp, mEp;
    if (mRp.map_io(kEcamRootPort, 0x1000) && mEp.map_io(kEcamSSD, 0x1000)) {
        x1e_board_pwr::MmioBus rb = { &mRp, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
        x1e_board_pwr::MmioBus eb = { &mEp, nvmeMapRd32, nvmeMapWr32, nvmeDelayUs };
        x1e_board_pwr::pcieProbePort(rb, rp);
        x1e_board_pwr::pcieProbePort(eb, ep);
    }
    mEp.release();
    mRp.release();
    char buf[320] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u ok=%llu active=%u applied=%u rp(exp=%#x lcap=%#x lctl=%#x l1ss=%#x cap=%#x ctl=%#x) ep(exp=%#x lcap=%#x lctl=%#x l1ss=%#x cap=%#x ctl=%#x)",
             __atomic_load_n(&gNvmeAspmSleep, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gNvmeAspmOk, __ATOMIC_RELAXED)),
             gNvmeAspmState.active ? 1u : 0u, gNvmeAspmState.appliedMode,
             rp.expOff, rp.lnkCap, rp.lnkCtlBoot, rp.l1ssOff, rp.l1ssCap, rp.l1ssCtl1Boot,
             ep.expOff, ep.lnkCap, ep.lnkCtlBoot, ep.l1ssOff, ep.l1ssCap, ep.l1ssCtl1Boot);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_nvme_aspm_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eNvmeAspmStatsSysctl, "A",
                  "X1E Campaign B2: NVMe PCIe6a ASPM L1/L1SS telemetry");

// Per-machine disk layout (config/machine.env -> -D flags). The build refuses to run without them.
#if !defined(X1E_NVME_SAFE_FIRST) || !defined(X1E_NVME_SAFE_LAST) || !defined(X1E_NVME_LOG_RING_LBA) || !defined(X1E_APFS_CONTAINER_UUID)
#error "X1E_NVME_SAFE_FIRST / X1E_NVME_SAFE_LAST / X1E_NVME_LOG_RING_LBA / X1E_APFS_CONTAINER_UUID must be set (config/machine.env)"
#endif

namespace {
constexpr uint64_t kLogRingFirstLba = X1E_NVME_LOG_RING_LBA;  // last 1 MiB of the iSC partition (tail slack after the 500 MiB container)
constexpr uint32_t kLogRingTotalBytes = 512 * 1024;   // 1024 LBAs = 512 KiB
constexpr uint32_t kLogRingHdrBytes = x1eklog::kHdrBytes;
constexpr uint32_t kLogRingBodyCap = kLogRingTotalBytes - kLogRingHdrBytes;
constexpr uint32_t kLogRingBlocks = kLogRingTotalBytes / 512;
constexpr uint64_t kLogKeepFirstLba = kLogRingFirstLba + kLogRingBlocks; // the other half of that 1 MiB: the last ring that ended around a sleep
constexpr uint64_t kLogResumeFastMs = 20000;  // after a wake: write every 250 ms
constexpr uint64_t kLogEntryMs = 60000;       // after the display went dark: write every 250 ms, then assume that no sleep follows
constexpr uint64_t kLogResumeMs = 120000;     // after a wake: a power loss still counts as one around a sleep
} // namespace

// Reads what the previous boot logged before this one overwrites it. A log that stops in or right after a sleep also goes to the second half
// of the log area, where it survives further reboots.
void
X1ENVMeBlock::keep_previous_klog()
{
    uint8_t *old = static_cast<uint8_t *>(IOMallocData(kLogRingTotalBytes));
    if (!old) {
        return;
    }
    const uint32_t chunk = (uint32_t)(kBounceBytes / block_size_);
    const uint32_t total = kLogRingTotalBytes / (uint32_t)block_size_;
    x1eklog::Header h = {};
    bool ok = true;
    bool kept = false;
    IOLockLock(io_lock_);
    for (uint32_t b = 0; ok && b < total; b += chunk) {
        ok = rw_blocks_locked(false, kLogRingFirstLba + b, chunk) == 0;
        if (ok) {
            memcpy(old + b * block_size_, bounce_.va, chunk * block_size_);
        }
    }
    ok = ok && x1eklog::decode(old, kLogRingTotalBytes, &h);
    if (ok && x1eklog::worthKeeping(h) && is_write_allowed(kLogKeepFirstLba, total) && rw_blocks_locked(false, kLogKeepFirstLba, 1) == 0) {
        // Only over an empty area or an earlier copy.
        const uint8_t *cur = static_cast<const uint8_t *>(bounce_.va);
        bool mine = memcmp(cur, "X1ELOG01", 8) == 0;
        if (!mine) {
            mine = true;
            for (uint32_t i = 0; mine && i < block_size_; i++) {
                mine = cur[i] == 0;
            }
        }
        kept = mine;
        for (uint32_t b = 0; kept && b < total; b += chunk) {
            memcpy(bounce_.va, old + b * block_size_, chunk * block_size_);
            kept = rw_blocks_locked(true, kLogKeepFirstLba + b, chunk, true) == 0;
        }
    }
    IOLockUnlock(io_lock_);
    if (!ok) {
        IOFreeData(old, kLogRingTotalBytes);
        IOLog("[x1e-klog] no readable log from the previous boot\n");
        return;
    }
    klog_prev_ = old;
    static const char *const names[] = {"running", "asleep", "just woken", "going to sleep"};
    IOLog("[x1e-klog] previous boot: last write while %s, seq=%u bytes=%u sleeps=%u time=%llu kept=%d\n",
          h.state < 4u ? names[h.state] : "?", h.seq, h.pos, h.sleeps, static_cast<unsigned long long>(h.wallSecs), kept ? 1 : 0);
}

// debug.x1e_klog_prev: the previous boot's log. debug.x1e_klog_kept: the last one that ended around a sleep. Plain text, for administrators
// only, like the system log.
int
x1eKlogSavedSysctl(struct sysctl_oid *, void *, int fromDisk, struct sysctl_req *req)
{
    if (req->newptr) {
        return EPERM;
    }
    kauth_cred_t cred = kauth_cred_get();
    int admin = 0;
    if (kauth_cred_getuid(cred) != 0 && (kauth_cred_ismember_gid(cred, 80 /* admin */, &admin) != 0 || !admin)) {
        return EPERM;
    }
    X1ENVMeBlock *self = X1ENVMeBlock::s_instance_;
    if (!self || (!fromDisk && !self->klog_prev_)) {
        return ENOENT;
    }
    uint8_t *raw = self->klog_prev_;
    int err = 0;
    if (fromDisk) {
        if (__atomic_load_n(&self->suspended_, __ATOMIC_ACQUIRE)) {
            return EBUSY;
        }
        raw = static_cast<uint8_t *>(IOMallocData(kLogRingTotalBytes));
        if (!raw) {
            return ENOMEM;
        }
        const uint32_t chunk = (uint32_t)(kBounceBytes / self->block_size_);
        const uint32_t total = kLogRingTotalBytes / (uint32_t)self->block_size_;
        IOLockLock(self->io_lock_);
        for (uint32_t b = 0; !err && b < total; b += chunk) {
            err = self->rw_blocks_locked(false, kLogKeepFirstLba + b, chunk) ? EIO : 0;
            if (!err) {
                memcpy(raw + b * self->block_size_, self->bounce_.va, chunk * self->block_size_);
            }
        }
        IOLockUnlock(self->io_lock_);
    }
    x1eklog::Header h = {};
    if (!err && !x1eklog::decode(raw, kLogRingTotalBytes, &h)) {
        err = ENOENT;
    }
    if (!err) {
        char head[128];
        snprintf(head, sizeof(head), "[x1e-klog] state=%u sleeps=%u seq=%u bytes=%u time=%llu\n", h.state, h.sleeps, h.seq, h.pos,
                 static_cast<unsigned long long>(h.wallSecs));
        err = SYSCTL_OUT(req, head, strlen(head));
        x1eklog::Span s[2];
        const unsigned n = x1eklog::orderedSpans(h, s);
        for (unsigned i = 0; !err && i < n; i++) {
            err = SYSCTL_OUT(req, raw + kLogRingHdrBytes + s[i].first, s[i].count);
        }
    }
    if (fromDisk) {
        IOFreeData(raw, kLogRingTotalBytes);
    }
    return err;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_klog_prev, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, x1eKlogSavedSysctl, "S", "Kernel log of the previous boot");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_klog_kept, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 1, x1eKlogSavedSysctl, "S", "Last kernel log that ended during or right after a sleep");

void
X1ENVMeBlock::setup_klog_ring()
{
    if (!is_write_allowed(kLogRingFirstLba, kLogRingTotalBytes / 512)) {
        return;
    }
    keep_previous_klog();
    klog_page_ = static_cast<uint8_t *>(IOMallocData(kLogRingTotalBytes));
    if (!klog_page_) {
        return;
    }
    bzero(klog_page_, kLogRingTotalBytes);
    // Copy early boot log from static 16 KiB kernel buffer into the 512 KiB ring body
    uint32_t early_pos = x1e_klog_pos;
    uint32_t early_cap = sizeof(x1e_klog_early);
    uint32_t copy_n = early_pos < early_cap ? early_pos : early_cap;
    if (copy_n > 0) {
        if (early_pos > early_cap) {
            uint32_t tail = early_pos % early_cap;
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early + tail, early_cap - tail);
            memcpy(klog_page_ + kLogRingHdrBytes + (early_cap - tail), x1e_klog_early, tail);
        } else {
            memcpy(klog_page_ + kLogRingHdrBytes, x1e_klog_early, copy_n);
        }
    }
    x1e_klog_buf = reinterpret_cast<char *>(klog_page_ + kLogRingHdrBytes);
    x1e_klog_cap = kLogRingBodyCap;
    x1e_klog_pos = copy_n;
    __builtin_arm_dsb(0xf);

    s_instance_ = this;
    klog_ready_ = true;
    x1e_klog_flush_fn = &X1ENVMeBlock::panicFlushLog;
    flush_klog(false);

    log_wl_ = IOWorkLoop::workLoop();
    if (log_wl_) {
        log_timer_ = IOTimerEventSource::timerEventSource(this, &X1ENVMeBlock::logTimerFired);
        if (log_timer_ && log_wl_->addEventSource(log_timer_) == kIOReturnSuccess) {
            log_timer_->setTimeoutMS(3000);
        }
    }
}

bool
X1ENVMeBlock::write_klog_blocks_locked(uint32_t first, uint32_t count, bool fua)
{
    const uint32_t max_chunk_blks = (uint32_t)(kBounceBytes / block_size_);
    while (count > 0) {
        const uint32_t chunk = count < max_chunk_blks ? count : max_chunk_blks;
        memcpy(bounce_.va, klog_page_ + first * block_size_, chunk * block_size_);
        if (rw_blocks_locked(true, kLogRingFirstLba + first, chunk, fua) != 0) {
            return false;
        }
        first += chunk;
        count -= chunk;
    }
    return true;
}

void
X1ENVMeBlock::set_klog_state(uint32_t state)
{
    __atomic_store_n(&klog_state_, state, __ATOMIC_RELEASE);
}

void
X1ENVMeBlock::flush_klog(bool panic_ctx)
{
    if (!klog_ready_ || !klog_page_) {
        return;
    }
    if (!panic_ctx) {
        if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE)) {
            return; // the drive is in its sleep state; the wake path writes what piled up
        }
        if (x1e_klog_pos == klog_last_pos_ && klog_state_ == klog_last_state_) {
            return;
        }
        IOLockLock(io_lock_);
    }
    const uint32_t cur_pos = x1e_klog_pos;
    x1eklog::Header h = {++klog_seq_, cur_pos, kLogRingBodyCap, klog_state_, klog_sleeps_, 0};
    if (!panic_ctx) {
        clock_sec_t secs = 0;
        clock_usec_t usecs = 0;
        clock_get_calendar_microtime(&secs, &usecs);
        h.wallSecs = static_cast<uint64_t>(secs);
    }
    x1eklog::encode(klog_page_, h);

    // Around a sleep the write must survive a power loss that follows at once.
    const bool fua = h.state != x1eklog::kRunning;
    x1eklog::Span span[2] = {{0u, kLogRingTotalBytes / (uint32_t)block_size_}, {0u, 0u}};
    unsigned spans = 1;
    if (!panic_ctx && !klog_full_) {
        spans = x1eklog::dirtyBlocks(klog_last_pos_, cur_pos, kLogRingBodyCap, 4096, (uint32_t)block_size_, span);
    }
    bool ok = true;
    for (unsigned i = 0; ok && i < spans; i++) {
        ok = write_klog_blocks_locked(span[i].first, span[i].count, fua);
    }
    ok = ok && write_klog_blocks_locked(0, 1, fua); // the header after the text it describes
    if (panic_ctx) {
        SQE fl = {};
        fl.cdw0 = 0x00;
        fl.nsid = 1;
        submit(io_, fl, nullptr);
    }
    klog_full_ = !ok;
    klog_last_pos_ = cur_pos;
    klog_last_state_ = h.state;
    if (!panic_ctx) {
        IOLockUnlock(io_lock_);
    }
}

void
X1ENVMeBlock::logTimerFired(OSObject *owner, IOTimerEventSource *sender)
{
    auto *self = OSDynamicCast(X1ENVMeBlock, owner);
    if (!self || self->klog_state_ == x1eklog::kSleeping) {
        return; // setPowerState() starts the timer again
    }
    uint32_t next = 3000;
    if (self->klog_state_ == x1eklog::kResumed) {
        const uint64_t since = nvmeNowMs() - self->klog_since_ms_;
        if (since < kLogResumeFastMs) {
            next = 250;
        } else if (since >= kLogResumeMs) {
            self->set_klog_state(x1eklog::kRunning);
        }
    } else if (self->klog_state_ == x1eklog::kEntering) {
        if (nvmeNowMs() - self->klog_since_ms_ < kLogEntryMs) {
            next = 250;
        } else {
            self->set_klog_state(x1eklog::kRunning);
        }
    }
    self->flush_klog(false);
    sender->setTimeoutMS(next);
}

// Stage 5 W4: synchronous flush for other native kexts' bring-up tracing (thread context only, takes io_lock_).
extern "C" void
x1e_klog_flush_now(void)
{
    if (X1ENVMeBlock::s_instance_) {
        X1ENVMeBlock::s_instance_->flush_klog(false);
    }
}

void
X1ENVMeBlock::note_sleep_entry(bool entering)
{
    if (!klog_ready_ || __atomic_load_n(&suspended_, __ATOMIC_ACQUIRE)) {
        return;
    }
    if (entering) {
        klog_since_ms_ = nvmeNowMs();
        set_klog_state(x1eklog::kEntering);
        flush_klog(false);
        if (log_timer_) {
            log_timer_->setTimeoutMS(250);
        }
    } else if (klog_state_ == x1eklog::kEntering) {
        set_klog_state(x1eklog::kRunning); // the sleep was called off
    }
}

// Called by the display driver when the screen goes dark and around its sleep steps.
extern "C" void
x1e_klog_sleep_entry(bool entering)
{
    if (X1ENVMeBlock::s_instance_) {
        X1ENVMeBlock::s_instance_->note_sleep_entry(entering);
    }
}

void
X1ENVMeBlock::panicFlushLog(void)
{
    if (s_instance_) {
        s_instance_->flush_klog(true);
    }
}

bool
X1ENVMeBlock::wait_ready(bool ready)
{
    for (uint32_t ms = 0; ms <= timeout_ms_; ms++) {
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (csts & kCSTS_CFS)) {
            IOLog("[x1e-nvme] CSTS=0x%08x (fatal) while waiting for RDY=%d\n", csts, ready);
            return false;
        }
        if (((csts & kCSTS_RDY) != 0) == ready) {
            return true;
        }
        IODelay(1000);
    }
    IOLog("[x1e-nvme] timeout (%u ms) waiting for RDY=%d, CSTS=0x%08x\n", timeout_ms_, ready, bar_.r32(kCSTS));
    return false;
}

int
X1ENVMeBlock::submit(Queue &q, SQE cmd, uint32_t *dw0_out)
{
    const uint16_t cid = q.next_cid++;
    cmd.cdw0 |= (uint32_t)cid << 16;
    SQE *sq = static_cast<SQE *>(q.sq.va);
    sq[q.tail] = cmd;
    IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&sq[q.tail], sizeof(SQE));
    __builtin_arm_dsb(0xf);
    q.tail = (q.tail + 1) % q.entries;
    bar_.w32(doorbell(q.qid, false), q.tail);

    volatile CQE *cq = static_cast<volatile CQE *>(q.cq.va);
    for (uint32_t us = 0; us < 5000000; ) {
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)&cq[q.head], sizeof(CQE));
        __builtin_arm_dsb(0xf);
        const uint16_t st = cq[q.head].status;
        if ((st & 1u) == q.phase) {
            const uint16_t got_cid = cq[q.head].cid;
            if (dw0_out) {
                *dw0_out = cq[q.head].dw0;
            }
            q.head = (q.head + 1) % q.entries;
            if (q.head == 0) {
                q.phase ^= 1;
            }
            bar_.w32(doorbell(q.qid, true), q.head);
            if (got_cid != cid) {
                IOLog("[x1e-nvme] completion cid %u != submitted %u\n", got_cid, cid);
            }
            return (st >> 1) & 0x7fff;
        }
        const uint32_t step = (us < 200) ? 1u : 10u;
        IODelay(step);
        us += step;
    }
    IOLog("[x1e-nvme] command opc 0x%02x qid %u timed out, CSTS=0x%08x\n", cmd.cdw0 & 0xff, q.qid, bar_.r32(kCSTS));
    return -1;
}

bool
X1ENVMeBlock::adopt_controller()
{
    Mapping rp, ssd;
    DMA ident;
    bool ok = false;

    if (!rp.map_io(kEcamRootPort, 0x1000) || !ssd.map_io(kEcamSSD, 0x1000)) {
        IOLog("[x1e-nvme] cannot map ECAM\n");
        goto out;
    }
    {
        const uint32_t ssd_id = ssd.r32(0);
        if (ssd_id == 0xffffffffu || ssd_id == 0) {
            IOLog("[x1e-nvme] no SSD behind PCIe6 root port\n");
            goto out;
        }
        const uint16_t rp_cmd = rp.r16(4), ssd_cmd = ssd.r16(4);
        if ((rp_cmd & 0x6) != 0x6) {
            rp.w16(4, rp_cmd | 0x6);
        }
        if ((ssd_cmd & 0x6) != 0x6) {
            ssd.w16(4, ssd_cmd | 0x6);
        }
        const uint64_t bar0 = ((uint64_t)ssd.r32(0x14) << 32) | (ssd.r32(0x10) & ~0xfULL);
        if (!bar0 || !bar_.map_io(bar0, 0x2000)) {
            IOLog("[x1e-nvme] cannot map BAR0 0x%llx\n", bar0);
            goto out;
        }
    }
    {
        const uint64_t cap = bar_.r64(kCAP);
        dstrd_ = (uint32_t)((cap >> 32) & 0xf);
        timeout_ms_ = (uint32_t)((cap >> 24) & 0xff) * 500u;
        if (timeout_ms_ == 0) {
            timeout_ms_ = 500;
        }
        const unsigned mqes = (unsigned)(cap & 0xffff) + 1;
        const unsigned mpsmin = (unsigned)((cap >> 48) & 0xf);
        if (mpsmin != 0 || mqes < kIOEntries) {
            IOLog("[x1e-nvme] unsupported CAP=0x%016llx\n", cap);
            goto out;
        }
    }

    if (!admin_.sq.alloc(kPageSize) || !admin_.cq.alloc(kPageSize) ||
        !io_.sq.alloc(kPageSize) || !io_.cq.alloc(kPageSize) ||
        !bounce_.alloc(kBounceBytes) || !prp_list_.alloc(kPageSize) ||
        !ident.alloc(kPageSize)) {
        IOLog("[x1e-nvme] DMA allocation failed\n");
        goto out;
    }

    bar_.w32(kCC, bar_.r32(kCC) & ~1u);
    if (!wait_ready(false)) {
        goto out;
    }
    admin_.entries = kAdminEntries;
    bar_.w32(kAQA, ((kAdminEntries - 1) << 16) | (kAdminEntries - 1));
    bar_.w64(kASQ, admin_.sq.pa);
    bar_.w64(kACQ, admin_.cq.pa);
    bar_.w32(kCC, (4u << 20) | (6u << 16) | 1u);
    if (!wait_ready(true)) {
        goto out;
    }

    // Identify Controller
    {
        SQE c = {};
        c.cdw0 = 0x06;
        c.prp1 = ident.pa;
        c.cdw10 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *id = static_cast<const uint8_t *>(ident.va);
        copy_trimmed(product_, sizeof(product_), id + 24, 40);
        copy_trimmed(revision_, sizeof(revision_), id + 64, 8);
        const struct x1e_nvme_ps_choice ps = x1e_nvme_pick_sleep_ps(id, kPageSize, 0u);
        npss_ = ps.npss;
        sleep_ps_ = ps.sleep_ps;
        sleep_ps_non_op_ = ps.non_op;
        sleep_ps_enlat_us_ = ps.enlat_us;
        sleep_ps_exlat_us_ = ps.exlat_us;
        sleep_ps_mw_ = ps.max_power_mw;
        IOLog("[x1e-nvme] PM: npss=%u target_ps=%u (nops=%u max_mw=%u enlat=%u us exlat=%u us)\n",
              npss_, sleep_ps_, sleep_ps_non_op_, sleep_ps_mw_, sleep_ps_enlat_us_, sleep_ps_exlat_us_);
    }

    // Identify Namespace 1
    {
        bzero(ident.va, kPageSize);
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        SQE c = {};
        c.cdw0 = 0x06;
        c.nsid = 1;
        c.prp1 = ident.pa;
        c.cdw10 = 0;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)ident.va, kPageSize);
        __builtin_arm_dsb(0xf);
        const uint8_t *ns = static_cast<const uint8_t *>(ident.va);
        blocks_ = OSReadLittleInt64(ns, 0);
        const unsigned flbas = ns[26] & 0xf;
        const unsigned lbads = ns[128 + 4 * flbas + 2];
        block_size_ = 1ULL << lbads;
        if (blocks_ == 0 || block_size_ < 512 || block_size_ > 4096) {
            IOLog("[x1e-nvme] invalid NS1 geometry: %llu x %llu\n", blocks_, block_size_);
            goto out;
        }
    }

    // Create IO CQ & SQ
    {
        io_.entries = kIOEntries;
        io_.qid = kIOQueueID;
        SQE c = {};
        c.cdw0 = 0x05;
        c.prp1 = io_.cq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
        c = {};
        c.cdw0 = 0x01;
        c.prp1 = io_.sq.pa;
        c.cdw10 = ((kIOEntries - 1) << 16) | kIOQueueID;
        c.cdw11 = ((uint32_t)kIOQueueID << 16) | 1;
        if (submit(admin_, c, nullptr) != 0) {
            goto out;
        }
    }

    discover_apfs_write_whitelist();
    IOLog("[x1e-nvme] X1ENVMeBlock ready (%s): \"%s\" fw \"%s\", %llu x %llu B (%llu MiB)\n",
        write_enabled_ ? "APFS-WHITELIST-RW" : "READ-ONLY",
        product_, revision_, blocks_, block_size_, (blocks_ * block_size_) >> 20);
    ok = true;

out:
    ident.release();
    ssd.release();
    rp.release();
    return ok;
}

void
X1ENVMeBlock::discover_apfs_write_whitelist()
{
    // Apple APFS GPT partition type GUID: 7C3457EF-0000-11AA-AA11-00306543ECAC
    static const uint8_t kAppleApfsGuid[16] = {
        0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Apple iBootSystemContainer (iSC / xART) GUID: 69646961-6700-11AA-AA11-00306543ECAC
    static const uint8_t kAppleIscGuid[16] = {
        0x61, 0x69, 0x64, 0x69, 0x00, 0x67, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    // Hard safety bounds: the gap between your last non-Apple partition and the next one (config/machine.env)
    constexpr uint64_t kSafeGapFirst = X1E_NVME_SAFE_FIRST;
    constexpr uint64_t kSafeGapLast  = X1E_NVME_SAFE_LAST;
    static_assert(kSafeGapFirst < kSafeGapLast, "X1E_NVME_SAFE_FIRST must be below X1E_NVME_SAFE_LAST");
    static_assert(kLogRingFirstLba >= kSafeGapFirst && kLogRingFirstLba + 1024 - 1 <= kSafeGapLast, "log ring must sit inside the safe gap");

    if (block_size_ != 512) {
        return;
    }
    if (rw_blocks_locked(false, 1, 1) != 0) {
        return;
    }
    const uint8_t *hdr = static_cast<const uint8_t *>(bounce_.va);
    if (memcmp(hdr, "EFI PART", 8) != 0) {
        return;
    }
    const uint64_t part_lba = OSReadLittleInt64(hdr, 72);
    const uint32_t num_entries = OSReadLittleInt32(hdr, 80);
    const uint32_t entry_sz = OSReadLittleInt32(hdr, 84);
    if (entry_sz != 128 || part_lba < 2 || num_entries == 0) {
        return;
    }

    const uint32_t scan_entries = num_entries < 32 ? num_entries : 32;
    const uint32_t scan_lbas = (scan_entries * 128 + 511) / 512;
    if (rw_blocks_locked(false, part_lba, scan_lbas) != 0) {
        return;
    }

    const uint8_t *pe = static_cast<const uint8_t *>(bounce_.va);
    write_range_count_ = 0;
    for (uint32_t i = 0; i < scan_entries; i++) {
        const uint8_t *e = pe + i * 128;
        const bool is_apfs = (memcmp(e, kAppleApfsGuid, 16) == 0);
        const bool is_isc  = (memcmp(e, kAppleIscGuid, 16) == 0);
        if (!is_apfs && !is_isc) {
            continue;
        }
        const uint64_t first = OSReadLittleInt64(e, 32);
        const uint64_t last = OSReadLittleInt64(e, 40);
        if (first >= kSafeGapFirst && last <= kSafeGapLast && last > first && write_range_count_ < 2) {
            write_ranges_[write_range_count_].first_lba = first;
            write_ranges_[write_range_count_].last_lba = last;
            write_range_count_++;
            IOLog("[x1e-nvme] write whitelist[%u] (%s): LBA %llu..%llu (%llu MiB)\n",
                write_range_count_ - 1, is_apfs ? "APFS" : "iSC",
                first, last, ((last - first + 1) * block_size_) >> 20);
        }
    }

    write_enabled_ = (write_range_count_ > 0);
    if (!write_enabled_) {
        IOLog("[x1e-nvme] write whitelist DISABLED (no qualifying Apple partitions); staying READ-ONLY\n");
    }
}

int
X1ENVMeBlock::rw_blocks_locked(bool write, uint64_t lba, uint32_t nblks, bool fua)
{
    const IOByteCount bytes = (IOByteCount)nblks * block_size_;
    const unsigned pages = (unsigned)((bytes + kPageSize - 1) / kPageSize);

    if (write) {
        // Defense-in-depth: enforce LBA whitelist directly before issuing NVMe Write
        if (!is_write_allowed(lba, nblks)) {
            return -2;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
        __builtin_arm_dsb(0xf);
    }

    SQE c = {};
    c.cdw0 = write ? 0x01u : 0x02u;   // NVMe Write (0x01) or Read (0x02)
    c.nsid = 1;
    c.prp1 = bounce_.pa;
    if (pages == 2) {
        c.prp2 = bounce_.pa + kPageSize;
    } else if (pages > 2) {
        uint64_t *prp = static_cast<uint64_t *>(prp_list_.va);
        for (unsigned i = 1; i < pages; i++) {
            prp[i - 1] = bounce_.pa + (uint64_t)i * kPageSize;
        }
        IOFlushProcessorCache(kernel_task, (IOVirtualAddress)prp_list_.va, (pages - 1) * sizeof(uint64_t));
        __builtin_arm_dsb(0xf);
        c.prp2 = prp_list_.pa;
    }
    c.cdw10 = (uint32_t)lba;
    c.cdw11 = (uint32_t)(lba >> 32);
    c.cdw12 = (nblks - 1) | (fua ? 1u << 30 : 0u); // Force Unit Access: on the medium before it completes

    int st = submit(io_, c, nullptr);
    if (st == 0) {
        if (!write) {
            IOFlushProcessorCache(kernel_task, (IOVirtualAddress)bounce_.va, bytes);
            __builtin_arm_dsb(0xf);
            read_ops_++;
        } else {
            write_ops_++;
        }
    }
    return st;
}

int
X1ENVMeBlock::set_power_state_locked(uint8_t ps)
{
    SQE c = {};
    c.cdw0 = 0x09;   /* Admin Set Features */
    c.cdw10 = 0x02;  /* Feature Identifier: Power Management */
    c.cdw11 = static_cast<uint32_t>(ps & 0x1fu);
    const int st = submit(admin_, c, nullptr);
    if (st == 0) {
        cur_ps_ = ps;
    }
    return st;
}

IOReturn
X1ENVMeBlock::doSynchronize(UInt64, UInt64, IOStorageSynchronizeOptions)
{
    if (!write_enabled_) {
        return kIOReturnSuccess;
    }
    IOLockLock(io_lock_);
    if (cur_ps_ != 0u) {
        (void)set_power_state_locked(0u);
    }
    SQE c = {};
    c.cdw0 = 0x00;   // NVMe Flush
    c.nsid = 1;
    int st = submit(io_, c, nullptr);
    IOLockUnlock(io_lock_);
    return (st == 0) ? kIOReturnSuccess : kIOReturnIOError;
}

IOReturn
X1ENVMeBlock::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 nblks,
                               IOStorageAttributes * /*attributes*/, IOStorageCompletion *completion)
{
    if (!buffer || nblks == 0 || block >= blocks_ || nblks > blocks_ - block) {
        IOStorage::complete(completion, kIOReturnBadArgument, 0);
        return kIOReturnSuccess;
    }

    const bool write = (buffer->getDirection() == kIODirectionOut);
    if (write) {
        if (!is_write_allowed(block, nblks)) {
            if (!write_warned_) {
                write_warned_ = true;
                IOLog("[x1e-nvme] BLOCKED out-of-whitelist write: lba=%llu nblks=%llu\n", block, nblks);
            }
            IOStorage::complete(completion, kIOReturnNotWritable, 0);
            return kIOReturnSuccess;
        }
    }

    const UInt64 max_chunk_blks = kBounceBytes / block_size_;
    const IOByteCount total = (IOByteCount)(nblks * block_size_);
    IOByteCount done = 0;

    IOReturn status = buffer->prepare();
    if (status == kIOReturnSuccess) {
        IOLockLock(io_lock_);
        if (cur_ps_ != 0u) {
            /* 极端竞态保护：若有内核 I/O 提前抵达，自动切回 PS0 防止读写超时 */
            (void)set_power_state_locked(0u);
        }
        const uint32_t csts = bar_.r32(kCSTS);
        if (csts == 0xffffffffu || (csts & kCSTS_CFS) || !(csts & kCSTS_RDY)) {
            IOLog("[x1e-nvme] controller not ready on I/O (CSTS=0x%08x)\n", csts);
            IOLockUnlock(io_lock_);
            buffer->complete();
            IOStorage::complete(completion, kIOReturnIOError, 0);
            return kIOReturnSuccess;
        }
        UInt64 cur_lba = block;
        UInt64 rem = nblks;
        while (rem > 0) {
            const uint32_t chunk = (uint32_t)(rem < max_chunk_blks ? rem : max_chunk_blks);
            const IOByteCount bytes = (IOByteCount)(chunk * block_size_);
            if (write && buffer->readBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            const int st = rw_blocks_locked(write, cur_lba, chunk);
            if (st != 0) {
                IOLog("[x1e-nvme] %s failed lba=%llu nblks=%u st=%d\n", write ? "WRITE" : "READ", cur_lba, chunk, st);
                status = (st == -2) ? kIOReturnNotWritable : kIOReturnIOError;
                break;
            }
            if (!write && buffer->writeBytes(done, bounce_.va, bytes) != bytes) {
                status = kIOReturnIOError;
                break;
            }
            cur_lba += chunk;
            rem -= chunk;
            done += bytes;
        }
        IOLockUnlock(io_lock_);
        buffer->complete();
    }

    IOStorage::complete(completion, status, (status == kIOReturnSuccess) ? total : done);
    return kIOReturnSuccess;
}

void
X1ENVMeBlock::publishAfterBSD(void *arg, wait_result_t)
{
    auto *self = static_cast<X1ENVMeBlock *>(arg);
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    self->registerService();
    IOLog("[x1e-nvme] X1ENVMeBlock published to IOStorageFamily after IOBSD\n");
    self->release();

    uint32_t grow = 0;
    if (PE_parse_boot_argn("x1e-apfs-grow", &grow, sizeof(grow)) && grow != 0) {
        IOSleep(25000);
        IOService *target = nullptr;
        for (int attempt = 0; attempt < 20 && !target; attempt++) {
            OSDictionary *m = IOService::serviceMatching("AppleAPFSContainer");
            OSIterator *it = m ? IOService::getMatchingServices(m) : nullptr;
            OSSafeReleaseNULL(m);
            if (it) {
                while (OSObject *o = it->getNextObject()) {
                    IOService *svc = OSDynamicCast(IOService, o);
                    OSString *uuid = svc ? OSDynamicCast(OSString, svc->getProperty("UUID")) : nullptr;
                    if (uuid && uuid->isEqualTo(X1E_APFS_CONTAINER_UUID)) {
                        svc->retain();
                        target = svc;
                        break;
                    }
                }
                it->release();
            }
            if (!target) {
                IOSleep(1000);
            }
        }
        if (!target) {
            IOLog("[x1e-nvme] apfs-grow: main AppleAPFSContainer not found\n");
        } else {
            OSNumber *cur_num = OSDynamicCast(OSNumber, target->getProperty("Size"));
            uint64_t cur_sz = cur_num ? cur_num->unsigned64BitValue() : 0;
            if (cur_sz >= 800000000000ULL) {
                IOLog("[x1e-nvme] apfs-grow: container already %llu B, skipping\n", cur_sz);
            } else {
                IOUserClient *uc = nullptr;
                IOReturn kr = target->newUserClient(kernel_task, (void *)kernel_task, 0, nullptr, &uc);
                if (kr != kIOReturnSuccess || !uc) {
                    IOLog("[x1e-nvme] apfs-grow: newUserClient failed kr=0x%x\n", kr);
                } else {
                    uint64_t in_size = 0;
                    uint8_t out_buf[16] = {};
                    IOExternalMethodArguments args = {};
                    args.version = kIOExternalMethodArgumentsCurrentVersion;
                    args.selector = 2;
                    args.structureInput = &in_size;
                    args.structureInputSize = sizeof(in_size);
                    args.structureOutput = out_buf;
                    args.structureOutputSize = sizeof(out_buf);

                    IOReturn mkr;
                    if (auto *uc22 = OSDynamicCast(IOUserClient2022, uc)) {
                        mkr = uc22->externalMethod(2, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args));
                    } else {
                        mkr = uc->externalMethod(2, &args);
                    }
                    int32_t apfs_err = *reinterpret_cast<int32_t *>(out_buf);
                    uint64_t new_sz = OSReadLittleInt64(out_buf, 8);
                    IOLog("[x1e-nvme] apfs-grow: resize(0) mkr=0x%x apfs_err=%d (0x%x) old=%llu new=%llu\n",
                        mkr, apfs_err, (uint32_t)apfs_err, cur_sz, new_sz);
                    uc->clientClose();
                    uc->release();
                }
            }
            target->release();
        }
        x1e_klog_flush_now();
    }

    thread_terminate(current_thread());
}

bool
X1ENVMeBlock::start(IOService *provider)
{
    if (!IOBlockStorageDevice::start(provider)) {
        return false;
    }
    io_lock_ = IOLockAlloc();
    if (!io_lock_ || !adopt_controller()) {
        return false;
    }
    setup_klog_ring();
    if (!s_instance_) {
        s_instance_ = this;
    }
    uint32_t nvmeMode = x1epower::sleepDefault(2u);
    PE_parse_boot_argn("x1e-nvme-sleep-mode", &nvmeMode, sizeof(nvmeMode));
    if (nvmeMode <= 2u) {
        __atomic_store_n(&gNvmeSleepMode, nvmeMode, __ATOMIC_RELEASE);
    }
    uint32_t nvmeAspm = x1epower::sleepDefault(2u);
    PE_parse_boot_argn("x1e-nvme-aspm-sleep", &nvmeAspm, sizeof(nvmeAspm));
    if (nvmeAspm <= 2u) {
        __atomic_store_n(&gNvmeAspmSleep, nvmeAspm, __ATOMIC_RELEASE);
    }
    if (!gNvmeSysctlsRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_nvme_sleep_mode);
        sysctl_register_oid(&sysctl__debug_x1e_nvme_sleep_stats);
        sysctl_register_oid(&sysctl__debug_x1e_nvme_aspm_sleep);
        sysctl_register_oid(&sysctl__debug_x1e_nvme_aspm_stats);
        sysctl_register_oid(&sysctl__debug_x1e_klog_prev);
        sysctl_register_oid(&sysctl__debug_x1e_klog_kept);
        gNvmeSysctlsRegistered = true;
    }
    const IOReturn pmRc = x1epower::join(this);
    IOLog("[x1e-nvme] IOPower tree join -> %#x (sleep-mode=%u target_ps=%u)\n",
          pmRc, __atomic_load_n(&gNvmeSleepMode, __ATOMIC_ACQUIRE), sleep_ps_);

    OSDictionary *protocol = OSDictionary::withCapacity(2);
    OSDictionary *device = OSDictionary::withCapacity(2);
    if (protocol && device) {
        OSString *bus = OSString::withCString(kIOPropertyPhysicalInterconnectTypeVirtual);
        OSString *loc = OSString::withCString(kIOPropertyInternalKey);
        OSString *prod = OSString::withCString(product_);
        OSString *vend = OSString::withCString(vendor_);
        protocol->setObject(kIOPropertyPhysicalInterconnectTypeKey, bus);
        protocol->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc);
        device->setObject(kIOPropertyProductNameKey, prod);
        device->setObject(kIOPropertyVendorNameKey, vend);
        setProperty(kIOPropertyProtocolCharacteristicsKey, protocol);
        setProperty(kIOPropertyDeviceCharacteristicsKey, device);
        OSSafeReleaseNULL(bus);
        OSSafeReleaseNULL(loc);
        OSSafeReleaseNULL(prod);
        OSSafeReleaseNULL(vend);
    }
    OSSafeReleaseNULL(protocol);
    OSSafeReleaseNULL(device);

    thread_t thread;
    retain();
    if (kernel_thread_start(&X1ENVMeBlock::publishAfterBSD, this, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        release();
        registerService();
    }
    return true;
}

void
X1ENVMeBlock::stop(IOService *provider)
{
    if (log_timer_) {
        log_timer_->cancelTimeout();
    }
    PMstop();
    IOBlockStorageDevice::stop(provider);
}

IOReturn
X1ENVMeBlock::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
    (void)whatDevice;
    const uint32_t mode = __atomic_load_n(&gNvmeSleepMode, __ATOMIC_ACQUIRE);
    if (mode == 0u || !io_lock_)
        return kIOPMAckImplied;

    if (powerStateOrdinal == x1epower::kOff) {
        if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) != 0u)
            return kIOPMAckImplied;
        const uint64_t t0 = nvmeNowMs();
        klog_sleeps_++;
        set_klog_state(x1eklog::kSleeping);
        if (log_timer_) {
            log_timer_->cancelTimeout();
        }
        if (klog_ready_) {
            flush_klog(false);
        }
        IOLockLock(io_lock_);
        int flushSt = 0;
        if (write_enabled_) {
            SQE fl = {};
            fl.cdw0 = 0x00; /* NVMe IO Flush */
            fl.nsid = 1;
            flushSt = submit(io_, fl, nullptr);
        }
        if (flushSt != 0) {
            __atomic_add_fetch(&sleep_fail_, 1ULL, __ATOMIC_RELAXED);
            IOLog("[x1e-nvme] setPowerState(kOff): Flush failed st=%d, requesting sleep-cancel\n", flushSt);
        }
        int psSt = 0;
        if (flushSt == 0 && mode >= 2u && sleep_ps_ > 0u) { // unwritten data stays on a powered drive
            psSt = set_power_state_locked(sleep_ps_);
            if (psSt != 0) {
                __atomic_add_fetch(&sleep_fail_, 1ULL, __ATOMIC_RELAXED);
                IOLog("[x1e-nvme] setPowerState(kOff): SetFeatures PS%u failed st=%d, requesting sleep-cancel\n",
                      sleep_ps_, psSt);
            }
        }
        IOLockUnlock(io_lock_);
        const bool lowPowerOk = flushSt == 0 && psSt == 0;
        if (!lowPowerOk) {
            const IOReturn cr = x1epower::cancelSystemSleep("X1ENVMeBlock", flushSt ? "nvme-flush-failed" : "nvme-set-ps-failed");
            if (cr == kIOReturnSuccess) {
                set_klog_state(x1eklog::kRunning);
                if (log_timer_)
                    log_timer_->setTimeoutMS(3000);
                return kIOPMAckImplied;
            }
        }
        __atomic_store_n(&suspended_, 1u, __ATOMIC_RELEASE);
        if (lowPowerOk)
            nvmeAspmEnterSleep();
        __atomic_add_fetch(&sleep_ok_, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&last_sleep_ms_, nvmeNowMs() - t0, __ATOMIC_RELEASE);
        x1epower::markQuiesced(x1epower::kQuiesceNvme, true);
        IOLog("[x1e-nvme] setPowerState(kOff): done in %llu ms (flush=%d cur_ps=%u)\n",
              static_cast<unsigned long long>(__atomic_load_n(&last_sleep_ms_, __ATOMIC_RELAXED)),
              flushSt, cur_ps_);
        return kIOPMAckImplied;
    }

    if (__atomic_load_n(&suspended_, __ATOMIC_ACQUIRE) == 0u)
        return kIOPMAckImplied;
    const uint64_t t0 = nvmeNowMs();
    nvmeAspmExitSleep();
    x1epower::markQuiesced(x1epower::kQuiesceNvme, false);
    IOLockLock(io_lock_);
    int wakeSt = 0;
    if (cur_ps_ != 0u) {
        wakeSt = set_power_state_locked(0u);
        if (wakeSt != 0) {
            __atomic_add_fetch(&sleep_fail_, 1ULL, __ATOMIC_RELAXED);
            IOLog("[x1e-nvme] setPowerState(kOn): SetFeatures PS0 failed st=%d\n", wakeSt);
        }
    }
    IOLockUnlock(io_lock_);
    __atomic_store_n(&suspended_, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&wake_ok_, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&last_wake_ms_, nvmeNowMs() - t0, __ATOMIC_RELEASE);
    IOLog("[x1e-nvme] setPowerState(kOn): done in %llu ms (wake_st=%d cur_ps=%u)\n",
          static_cast<unsigned long long>(__atomic_load_n(&last_wake_ms_, __ATOMIC_RELAXED)),
          wakeSt, cur_ps_);
    klog_since_ms_ = nvmeNowMs();
    set_klog_state(x1eklog::kResumed);
    if (wakeSt == 0) {
        flush_klog(false); // the rest of the wake may not get far enough for the timer
    }
    if (log_timer_) {
        log_timer_->setTimeoutMS(wakeSt == 0 ? 250 : 3000);
    }
    return kIOPMAckImplied;
}

void
X1ENVMeBlock::free()
{
    bounce_.release();
    prp_list_.release();
    io_.release();
    admin_.release();
    bar_.release();
    if (io_lock_) {
        IOLockFree(io_lock_);
        io_lock_ = nullptr;
    }
    IOBlockStorageDevice::free();
}

extern "C" {
kern_return_t x1e_nvme_block_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_nvme_block_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
