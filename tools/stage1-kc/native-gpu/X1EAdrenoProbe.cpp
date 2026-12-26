// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoProbe: Stage 4.1 / 4.2 hardware bring-up probe for Qualcomm X1E80100
// Adreno X1-85 (qcom,adreno-43050c01) running at EL1 under Gunyah on bare-metal macOS 27.
//
// Register specifications from upstream Linux gpucc-x1e80100.c / gcc-x1e80100.c / x1e80100.dtsi;
// staged GDSC/PLL/RCG bring-up flow inspired by UniXNU Sm8550 GpuPowerBoard.h (BSD-2-Clause-Patent).
//
// Boot-arg `x1e-gpu-power=<n>` (default 2):
//   0 : strictly read-only (Stage 4.1 behavior)
//   1 : power up GPU_CX_GDSC + enable AHB/SMMU clocks -> read GPU SMMU GR0 + SMR/S2CR
//   2 : also bring up GPLL0 vote + GPU_CC_PLL1 (440 MHz) + HUB (200 MHz) + GMU (220 MHz)
//       + GMU branch clocks -> read-only probe GMU core / RSCC / CX_MISC status registers

#include "X1EAdrenoGmu.h"
#include "../native-display/X1EPowerContract.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

namespace {

static constexpr IOPhysicalAddress kCmdDbPhys     = 0x81C60000ULL;
static constexpr uint32_t          kCmdDbBytes    = 0x20000u; // 128 KiB
static constexpr IOPhysicalAddress kGccVotePhys   = 0x00152000ULL;
static constexpr uint32_t          kGccVoteBytes  = 0x1000u;
static constexpr IOPhysicalAddress kGccGpuPhys    = 0x00171000ULL;
static constexpr uint32_t          kGccGpuBytes   = 0x1000u;
static constexpr IOPhysicalAddress kGpuccPhys     = 0x03D90000ULL;
static constexpr uint32_t          kGpuccBytes    = 0xA000u;
static constexpr IOPhysicalAddress kGpuSmmuPhys   = 0x03DA0000ULL;
static constexpr uint32_t          kGpuSmmuGr0Len = 0x1000u;
static constexpr IOPhysicalAddress kGmuCorePhys   = 0x03D6A000ULL;
static constexpr uint32_t          kGmuCoreBytes  = 0x35000u;
static constexpr IOPhysicalAddress kGmuRsccPhys   = 0x03D50000ULL;
static constexpr uint32_t          kGmuRsccBytes  = 0x10000u;
static constexpr IOPhysicalAddress kCxMiscPhys    = 0x03D9E000ULL;
static constexpr uint32_t          kCxMiscBytes   = 0x1000u;

// GCC offsets relative to mapped page
static constexpr uint32_t kGccGpll0VoteOff   = 0x000u; // 0x52000: bit 15/16 gpu gpll0/div votes
static constexpr uint32_t kGccCfgAhbOff      = 0x004u; // 0x71004
static constexpr uint32_t kGccMemnocGfxOff   = 0x010u; // 0x71010
static constexpr uint32_t kGccSnocDvmGfxOff  = 0x018u; // 0x71018
static constexpr uint32_t kGccDdrssGpuAxiOff = 0x15Cu; // 0x7115c (X1E80100)

// GPUCC offsets relative to 0x03d90000
static constexpr uint32_t kCcPll1Base        = 0x1000u; // Lucid OLE (440 MHz -> /2 = 220 MHz)
static constexpr uint32_t kCcSmmuVoteCbcr    = 0x7000u;
static constexpr uint32_t kCcCxoAonCbcr      = 0x9004u;
static constexpr uint32_t kCcDemetCbcr       = 0x900Cu;
static constexpr uint32_t kCcGxGdscr         = 0x905Cu;
static constexpr uint32_t kCcCxGdscr         = 0x9108u;
static constexpr uint32_t kCcAhbCbcr         = 0x911Cu;
static constexpr uint32_t kCcCxGmuCbcr       = 0x913Cu;
static constexpr uint32_t kCcCxoCbcr         = 0x9144u;
static constexpr uint32_t kCcHubCxIntCbcr    = 0x9148u;
static constexpr uint32_t kCcGmuRcgr         = 0x9318u;
static constexpr uint32_t kCcCbClkCbcr       = 0x93A4u; // critical CBCR
static constexpr uint32_t kCcHubRcgr         = 0x93ECu;
static constexpr uint32_t kCcCxGdsHwCtrl     = 0x953Cu;

// GMU / RSCC / CX_MISC read-only probe offsets
static constexpr uint32_t kGmuCm3SysResetOff = 0x1F800u * 4u - 0x6A000u; // 0x14000
static constexpr uint32_t kGmuHfiStatusOff   = 0x1F980u * 4u - 0x6A000u; // 0x14600
static constexpr uint32_t kRsccSeqBusyOff    = 0x00101u * 4u;            // 0x00404
static constexpr uint32_t kCxMiscTcmRetOff   = 0x00039u * 4u;            // 0x000E4

static inline uint32_t rd32(volatile uint32_t *base, uint32_t off)
{
    uint32_t v = base[off / 4u];
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t val)
{
    base[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void setBit0(volatile uint32_t *base, uint32_t off)
{
    uint32_t v = rd32(base, off);
    if (!(v & 1u))
        wr32(base, off, v | 1u);
}

static inline bool clockOn(uint32_t cbcr)
{
    return (cbcr != 0xffffffffu) && ((cbcr & 0x80000000u) == 0u);
}

static inline bool gdscOn(uint32_t v)
{
    return (v != 0xffffffffu) && ((v & 0x80000000u) != 0u);
}

static inline uint16_t u16le(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

static inline uint32_t u32le(const uint8_t *p)
{
    return static_cast<uint32_t>(u16le(p)) | (static_cast<uint32_t>(u16le(p + 2)) << 16);
}

static bool nameEq8(const uint8_t *a, const char *b)
{
    for (unsigned i = 0; i < 8; i++) {
        if (a[i] != static_cast<uint8_t>(b[i]))
            return false;
    }
    return true;
}

struct MmioMap {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;

    bool open(IOPhysicalAddress phys, uint32_t bytes, bool writable)
    {
        IODirection dir = writable ? kIODirectionInOut : kIODirectionIn;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, dir);
        if (!md)
            return false;
        IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
        if (!writable)
            opts |= kIOMapReadOnly;
        map = md->createMappingInTask(kernel_task, 0, opts);
        md->release();
        if (!map)
            return false;
        va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        return va != nullptr;
    }

    void close()
    {
        if (map) {
            map->release();
            map = nullptr;
            va = nullptr;
        }
    }

    ~MmioMap() { close(); }
};

static void probeCmdDb()
{
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kCmdDbPhys, kCmdDbBytes, kIODirectionIn);
    if (!md) {
        IOLog("[x1e-gpu] cmd-db: descriptor failed\n");
        return;
    }
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    md->release();
    if (!map) {
        IOLog("[x1e-gpu] cmd-db: map 0x%llx failed\n", (unsigned long long)kCmdDbPhys);
        return;
    }
    const uint8_t *data = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    uint32_t ver = u32le(data + 0);
    uint32_t magic = u32le(data + 4);
    IOLog("[x1e-gpu] cmd-db @ %#llx: ver=%#x magic=%#x (%s)\n",
          (unsigned long long)kCmdDbPhys, ver, magic, (magic == 0x0c0330dbu) ? "VALID" : "BAD");
    if (magic == 0x0c0330dbu) {
        static const char kNames[8][8] = {
            {'g','f','x','.','l','v','l',0},
            {'m','x','.','l','v','l',0,0},
            {'c','x','.','l','v','l',0,0},
            {'g','m','x','c','.','l','v','l'},
            {'S','H','0',0,0,0,0,0},
            {'M','C','0',0,0,0,0,0},
            {'A','C','V',0,0,0,0,0},
            {'C','N','0',0,0,0,0,0},
        };
        for (unsigned i = 0; i < 8; i++) {
            const uint8_t *r = data + 8 + 16 * i;
            uint16_t slv = u16le(r + 0);
            uint16_t hdrOff = u16le(r + 2);
            uint16_t auxOff = u16le(r + 4);
            uint16_t cnt = u16le(r + 6);
            if (!slv) break;
            size_t head = 144u + hdrOff;
            size_t auxBase = 144u + auxOff;
            for (unsigned j = 0; j < cnt; j++) {
                size_t at = head + (size_t)j * 24u;
                if (at + 24u > kCmdDbBytes) break;
                const uint8_t *e = data + at;
                for (unsigned n = 0; n < 8; n++) {
                    if (nameEq8(e, kNames[n])) {
                        uint32_t addr = u32le(e + 16);
                        uint16_t len = u16le(e + 20);
                        uint16_t off = u16le(e + 22);
                        char label[9];
                        memcpy(label, kNames[n], 8);
                        label[8] = '\0';
                        IOLog("[x1e-gpu]   cmd-db[%s]: slv=%u addr=%#x auxLen=%u auxOff=%#zx\n",
                              label, slv, addr, len, auxBase + off);
                    }
                }
            }
        }
    }
    map->release();
}

static bool configureAndEnablePll1(volatile uint32_t *cc)
{
    uint32_t mode = rd32(cc, kCcPll1Base + 0x00u);
    uint32_t opmode = rd32(cc, kCcPll1Base + 0x04u);
    if ((opmode & 1u) && (mode & 1u)) {
        IOLog("[x1e-gpu] PLL1 already running: MODE=%#x OPMODE=%#x L=%#x\n",
              mode, opmode, rd32(cc, kCcPll1Base + 0x10u));
        return true;
    }

    // Lucid OLE config for X1E80100 gpu_cc_pll1 (440 MHz = 19.2 * (0x16 + 0xeaaa/0x10000))
    static const struct { uint32_t off; uint32_t val; } kCfg[] = {
        { 0x10u, 0x16u | (0x44u << 16) | (0x44u << 24) }, // L_VAL
        { 0x14u, 0xEAAAu },                               // ALPHA_VAL
        { 0x20u, 0x20485699u },                           // CONFIG_CTL
        { 0x24u, 0x00182261u },                           // CONFIG_CTL_U
        { 0x28u, 0x82AA299Cu },                           // CONFIG_CTL_U1
        { 0x1Cu, 0x00000005u },                           // USER_CTL_U
        { 0x30u, 0x00000003u },                           // TEST_CTL_U
        { 0x34u, 0x00009000u },                           // TEST_CTL_U1
        { 0x38u, 0x00000034u },                           // TEST_CTL_U2
    };
    for (unsigned i = 0; i < sizeof(kCfg) / sizeof(kCfg[0]); i++)
        wr32(cc, kCcPll1Base + kCfg[i].off, kCfg[i].val);

    mode = rd32(cc, kCcPll1Base + 0x00u);
    wr32(cc, kCcPll1Base + 0x00u, mode & ~1u); // clear OUTCTRL
    wr32(cc, kCcPll1Base + 0x04u, 0u);         // STANDBY
    mode = rd32(cc, kCcPll1Base + 0x00u);
    wr32(cc, kCcPll1Base + 0x00u, mode | 4u);  // RESET_N
    wr32(cc, kCcPll1Base + 0x04u, 1u);         // RUN

    bool locked = false;
    unsigned polls = 0;
    for (unsigned i = 0; i < 1500u; i++) {
        polls = i + 1;
        mode = rd32(cc, kCcPll1Base + 0x00u);
        if (mode & 0x80000000u) {
            locked = true;
            break;
        }
        IODelay(1);
    }
    if (!locked) {
        IOLog("[x1e-gpu] PLL1 lock TIMEOUT after %u us: MODE=%#x OPMODE=%#x\n",
              polls, mode, rd32(cc, kCcPll1Base + 0x04u));
        return false;
    }

    uint32_t user = rd32(cc, kCcPll1Base + 0x18u);
    wr32(cc, kCcPll1Base + 0x18u, user | 0x7u); // PLL_OUT_MASK
    mode = rd32(cc, kCcPll1Base + 0x00u);
    wr32(cc, kCcPll1Base + 0x00u, mode | 1u);   // OUTCTRL
    IOLog("[x1e-gpu] PLL1 locked in %u us: MODE=%#x OPMODE=%#x USER=%#x\n",
          polls, rd32(cc, kCcPll1Base + 0x00u), rd32(cc, kCcPll1Base + 0x04u), rd32(cc, kCcPll1Base + 0x18u));
    return true;
}

static bool setRcg2(volatile uint32_t *cc, uint32_t rcgr, uint32_t sel, uint32_t hidDiv, const char *name)
{
    uint32_t cmd = rd32(cc, rcgr);
    wr32(cc, rcgr, cmd | 2u); // ROOT_EN
    bool rootOn = false;
    for (unsigned i = 0; i < 500u; i++) {
        cmd = rd32(cc, rcgr);
        if (!(cmd & 0x80000000u)) {
            rootOn = true;
            break;
        }
        IODelay(1);
    }
    if (!rootOn) {
        IOLog("[x1e-gpu] RCG %s ROOT_OFF timeout: CMD=%#x\n", name, cmd);
        return false;
    }

    uint32_t cfg = rd32(cc, rcgr + 4u);
    constexpr uint32_t kCfgClear = 0x1Fu | (7u << 8) | (3u << 12) | (1u << 20);
    wr32(cc, rcgr + 4u, (cfg & ~kCfgClear) | (sel << 8) | hidDiv);

    cmd = rd32(cc, rcgr);
    wr32(cc, rcgr, cmd | 1u); // CMD_UPDATE
    bool updated = false;
    unsigned polls = 0;
    for (unsigned i = 0; i < 500u; i++) {
        polls = i + 1;
        cmd = rd32(cc, rcgr);
        if (!(cmd & 1u)) {
            updated = true;
            break;
        }
        IODelay(1);
    }
    wr32(cc, rcgr, cmd & ~2u); // clear ROOT_EN
    IOLog("[x1e-gpu] RCG %s: %s (%u us) CMD=%#x CFG=%#x\n",
          name, updated ? "OK" : "TIMEOUT", polls, rd32(cc, rcgr), rd32(cc, rcgr + 4u));
    return updated;
}

static void probeGpuHardware(uint32_t powerMode)
{
    MmioMap gccVote, gccGpu, gpucc;
    if (!gccGpu.open(kGccGpuPhys, kGccGpuBytes, powerMode >= 2)) {
        IOLog("[x1e-gpu] GCC(0x171000) map failed\n");
        return;
    }
    gccVote.open(kGccVotePhys, kGccVoteBytes, powerMode >= 2);

    uint32_t gccAhb    = rd32(gccGpu.va, kGccCfgAhbOff);
    uint32_t gccMemnoc = rd32(gccGpu.va, kGccMemnocGfxOff);
    uint32_t gccSnoc   = rd32(gccGpu.va, kGccSnocDvmGfxOff);
    uint32_t gccAxi    = rd32(gccGpu.va, kGccDdrssGpuAxiOff);
    uint32_t gccPllV   = gccVote.va ? rd32(gccVote.va, kGccGpll0VoteOff) : 0xffffffffu;
    IOLog("[x1e-gpu] GCC: cfg_ahb=%#x(en=%u) memnoc=%#x snoc=%#x ddrss_axi=%#x gpll0_vote=%#x\n",
          gccAhb, gccAhb & 1u, gccMemnoc, gccSnoc, gccAxi, gccPllV);

    if (gccAhb == 0xffffffffu || !(gccAhb & 1u)) {
        IOLog("[x1e-gpu] GPUCC skipped: gcc_gpu_cfg_ahb_clk is not enabled\n");
        return;
    }

    if (!gpucc.open(kGpuccPhys, kGpuccBytes, powerMode >= 1)) {
        IOLog("[x1e-gpu] GPUCC(0x3d90000) map failed\n");
        return;
    }

    uint32_t cxGdscr   = rd32(gpucc.va, kCcCxGdscr);
    uint32_t cxHwCtrl  = rd32(gpucc.va, kCcCxGdsHwCtrl);
    uint32_t gxGdscr   = rd32(gpucc.va, kCcGxGdscr);
    uint32_t ahbCbcr   = rd32(gpucc.va, kCcAhbCbcr);
    uint32_t smmuCbcr  = rd32(gpucc.va, kCcSmmuVoteCbcr);
    uint32_t cxGmuCbcr = rd32(gpucc.va, kCcCxGmuCbcr);
    uint32_t cbCbcr    = rd32(gpucc.va, kCcCbClkCbcr);
    IOLog("[x1e-gpu] GPUCC before: CX=%#x(on=%u) CX_HW=%#x GX=%#x AHB=%#x SMMU=%#x CX_GMU=%#x CB=%#x\n",
          cxGdscr, gdscOn(cxGdscr) ? 1u : 0u, cxHwCtrl, gxGdscr, ahbCbcr, smmuCbcr, cxGmuCbcr, cbCbcr);

    // Stage 4.2A: Power up GPU_CX_GDSC and enable AHB + SMMU vote clocks
    if (powerMode >= 1) {
        if (!gdscOn(cxGdscr)) {
            wr32(gpucc.va, kCcCxGdscr, cxGdscr & ~1u); // clear SW_COLLAPSE
            IODelay(1);
            unsigned waited = 0;
            for (;;) {
                cxHwCtrl = rd32(gpucc.va, kCcCxGdsHwCtrl);
                if (gdscOn(cxHwCtrl) || waited >= 2000u)
                    break;
                IODelay(10);
                waited += 10u;
            }
            if (gdscOn(cxHwCtrl)) {
                uint32_t v = rd32(gpucc.va, kCcCxGdscr);
                v |= (1u << 14) | (1u << 13); // RETAIN_MEM | RETAIN_PERIPH
                wr32(gpucc.va, kCcCxGdscr, v);
                IODelay(1);
                v |= (1u << 11); // RETAIN_FF_ENABLE
                wr32(gpucc.va, kCcCxGdscr, v);
                IODelay(1);
            }
            cxGdscr = rd32(gpucc.va, kCcCxGdscr);
            IOLog("[x1e-gpu] GPU_CX_GDSC enable (%u us): CX=%#x(on=%u) CX_HW=%#x(on=%u)\n",
                  waited, cxGdscr, gdscOn(cxGdscr) ? 1u : 0u, cxHwCtrl, gdscOn(cxHwCtrl) ? 1u : 0u);
        }

        if (gdscOn(cxGdscr) || gdscOn(cxHwCtrl)) {
            setBit0(gpucc.va, kCcCbClkCbcr);
            setBit0(gpucc.va, kCcAhbCbcr);
            setBit0(gpucc.va, kCcSmmuVoteCbcr);
            unsigned waited = 0;
            for (;;) {
                smmuCbcr = rd32(gpucc.va, kCcSmmuVoteCbcr);
                if (clockOn(smmuCbcr) || waited >= 500u)
                    break;
                IODelay(10);
                waited += 10u;
            }
            ahbCbcr = rd32(gpucc.va, kCcAhbCbcr);
            IOLog("[x1e-gpu] SMMU/AHB clocks (%u us): AHB=%#x(on=%u) SMMU=%#x(on=%u) CB=%#x\n",
                  waited, ahbCbcr, clockOn(ahbCbcr) ? 1u : 0u, smmuCbcr, clockOn(smmuCbcr) ? 1u : 0u,
                  rd32(gpucc.va, kCcCbClkCbcr));
        }
    }

    bool cxPowered = gdscOn(cxGdscr) || gdscOn(cxHwCtrl);
    if (!cxPowered || !clockOn(smmuCbcr)) {
        IOLog("[x1e-gpu] GPU SMMU skipped: CX=%u SMMU_CLK=%u\n",
              cxPowered ? 1u : 0u, clockOn(smmuCbcr) ? 1u : 0u);
        return;
    }

    // Stage 4.2B: Read-only probe of GPU SMMU GR0 (0x03da0000)
    {
        MmioMap smmu;
        if (smmu.open(kGpuSmmuPhys, kGpuSmmuGr0Len, false)) {
            uint32_t scr0 = rd32(smmu.va, 0x00u);
            uint32_t idr0 = rd32(smmu.va, 0x20u);
            uint32_t idr1 = rd32(smmu.va, 0x24u);
            uint32_t idr2 = rd32(smmu.va, 0x28u);
            uint32_t gfsr = rd32(smmu.va, 0x48u);
            uint32_t numSmr = idr0 & 0xFFu;
            uint32_t numCb  = idr1 & 0xFFu;
            IOLog("[x1e-gpu] GPU_SMMU(0x3da0000): SCR0=%#x IDR0=%#x(smrg=%u) IDR1=%#x(cb=%u) IDR2=%#x GFSR=%#x\n",
                  scr0, idr0, numSmr, idr1, numCb, idr2, gfsr);
            uint32_t validCnt = 0;
            for (uint32_t i = 0; i < numSmr && i < 128u; i++) {
                uint32_t smr = rd32(smmu.va, 0x800u + 4u * i);
                if (smr & 0x80000000u) {
                    uint32_t s2cr = rd32(smmu.va, 0xC00u + 4u * i);
                    validCnt++;
                    if (validCnt <= 16u) {
                        IOLog("[x1e-gpu]   SMR[%u]=%#x(id=%#x mask=%#x) S2CR[%u]=%#x\n",
                              i, smr, smr & 0x7FFFu, (smr >> 16) & 0x7FFFu, i, s2cr);
                    }
                }
            }
            IOLog("[x1e-gpu] GPU_SMMU valid SMR count: %u\n", validCnt);
        } else {
            IOLog("[x1e-gpu] GPU_SMMU map failed\n");
        }
    }

    if (powerMode < 2)
        return;

    // Stage 4.2C: Bring up GMU clock tree (GPLL0 vote, PLL1 440 MHz, HUB 200 MHz, GMU 220 MHz, branches)
    if (gccVote.va) {
        uint32_t v = rd32(gccVote.va, kGccGpll0VoteOff);
        constexpr uint32_t kGpll0Mask = (1u << 15) | (1u << 16);
        if ((v & kGpll0Mask) != kGpll0Mask) {
            wr32(gccVote.va, kGccGpll0VoteOff, v | kGpll0Mask);
            IODelay(10);
        }
        IOLog("[x1e-gpu] GCC GPLL0 vote: %#x -> %#x\n", v, rd32(gccVote.va, kGccGpll0VoteOff));
    }

    if (!configureAndEnablePll1(gpucc.va))
        return;
    if (!setRcg2(gpucc.va, kCcHubRcgr, 5u, 5u, "hub_200M")) // GPLL0(600M) / 3 = 200 MHz
        return;
    if (!setRcg2(gpucc.va, kCcGmuRcgr, 3u, 3u, "gmu_220M")) // PLL1(440M) / 2 = 220 MHz
        return;

    setBit0(gpucc.va, kCcCxoAonCbcr);
    setBit0(gpucc.va, kCcDemetCbcr);
    setBit0(gpucc.va, kCcAhbCbcr);
    setBit0(gpucc.va, kCcCxGmuCbcr);
    setBit0(gpucc.va, kCcCxoCbcr);
    setBit0(gpucc.va, kCcHubCxIntCbcr);
    setBit0(gccGpu.va, kGccDdrssGpuAxiOff);
    setBit0(gccGpu.va, kGccMemnocGfxOff);

    unsigned waited = 0;
    for (;;) {
        cxGmuCbcr = rd32(gpucc.va, kCcCxGmuCbcr);
        if (clockOn(cxGmuCbcr) || waited >= 500u)
            break;
        IODelay(1);
        waited++;
    }
    ahbCbcr = rd32(gpucc.va, kCcAhbCbcr);
    IOLog("[x1e-gpu] GMU branches (%u us): AHB=%#x(on=%u) CX_GMU=%#x(on=%u) CXO=%#x HUB_CX=%#x DEMET=%#x\n",
          waited, ahbCbcr, clockOn(ahbCbcr) ? 1u : 0u, cxGmuCbcr, clockOn(cxGmuCbcr) ? 1u : 0u,
          rd32(gpucc.va, kCcCxoCbcr), rd32(gpucc.va, kCcHubCxIntCbcr), rd32(gpucc.va, kCcDemetCbcr));

    if (!clockOn(ahbCbcr) || !clockOn(cxGmuCbcr)) {
        IOLog("[x1e-gpu] GMU probe skipped: AHB or CX_GMU clock not running\n");
        return;
    }

    // Stage 4.2D: Read-only probe of GMU core, RSCC, and CX_MISC
    MmioMap gmuCore, gmuRscc, cxMisc;
    uint32_t sysReset = 0xffffffffu, hfiStatus = 0xffffffffu;
    uint32_t rsccBusy = 0xffffffffu, tcmRet = 0xffffffffu;
    if (gmuCore.open(kGmuCorePhys, kGmuCoreBytes, false)) {
        sysReset  = rd32(gmuCore.va, kGmuCm3SysResetOff);
        hfiStatus = rd32(gmuCore.va, kGmuHfiStatusOff);
    }
    if (gmuRscc.open(kGmuRsccPhys, kGmuRsccBytes, false)) {
        rsccBusy = rd32(gmuRscc.va, kRsccSeqBusyOff);
    }
    if (cxMisc.open(kCxMiscPhys, kCxMiscBytes, false)) {
        tcmRet = rd32(cxMisc.va, kCxMiscTcmRetOff);
    }
    IOLog("[x1e-gpu] GMU/RSCC/CX_MISC read-only: CM3_SYSRESET=%#x HFI_STATUS=%#x RSCC_BUSY=%#x TCM_RET=%#x\n",
          sysReset, hfiStatus, rsccBusy, tcmRet);

    if (powerMode >= 3 && sysReset == 1u && hfiStatus == 0u && rsccBusy == 0u && tcmRet == 0u) {
        gmuCore.close();
        gmuRscc.close();
        cxMisc.close();
        x1eAdrenoGmuBringup(gpucc.va);
    }
}

} // namespace

class X1EAdrenoProbe : public IOService {
    OSDeclareDefaultStructors(X1EAdrenoProbe)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
};
OSDefineMetaClassAndStructors(X1EAdrenoProbe, IOService)

bool X1EAdrenoProbe::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t enableProbe = 1;
    uint32_t powerMode = 3;
    PE_parse_boot_argn("x1e-gpu-probe", &enableProbe, sizeof(enableProbe));
    PE_parse_boot_argn("x1e-gpu-power", &powerMode, sizeof(powerMode));
    IOLog("[x1e-gpu] X1EAdrenoProbe starting (probe=%u power=%u)\n", enableProbe, powerMode);
    if (enableProbe) {
        probeCmdDb();
        probeGpuHardware(powerMode);
    }
    const IOReturn pmRc = x1epower::join(this);
    IOLog("[x1e-gpu] IOPower tree join -> %#x\n", pmRc);
    registerService();
    return true;
}

void X1EAdrenoProbe::stop(IOService *provider)
{
    PMstop();
    IOService::stop(provider);
}

IOReturn X1EAdrenoProbe::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
    (void)powerStateOrdinal;
    (void)whatDevice;
    /* GPU Slumber 与时钟门控已由 PreSleep/PostWake 协调器按严格依赖顺序执行，此处仅维护电源树节点状态 */
    return kIOPMAckImplied;
}

extern "C" {
kern_return_t x1e_adreno_probe_start(kmod_info_t *, void *)
{
    IOLog("[x1e-gpu] X1EAdrenoProbe loaded\n");
    return KERN_SUCCESS;
}

kern_return_t x1e_adreno_probe_stop(kmod_info_t *, void *)
{
    return KERN_SUCCESS;
}
}
