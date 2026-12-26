/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4PcieTunnel.h: Yoga Slim 7x (X1E80100) 三口 Tunnel PCIe 根复合体 (PCI0/PCI1/PCI2)
 * 启动、RC 模式切换、iATU 配置/内存窗口编程、LTSSM 训练、通用 PCIe 拓扑扫描与安全拆解。
 *
 * 硬件规格严格核对自本机 ACPI DSDT/MCFG 与 gcc-x1e80100 时钟表（净室实现，不复制 GPL 代码）。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef X1E_USB4_KERNEL
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#endif

namespace x1e_usb4 {

struct PcieClkVote {
    uint32_t haltReg;
    uint32_t voteReg;
    uint8_t  voteBit;
};

struct PcieTunnelHwCfg {
    uint32_t portIndex;
    uint64_t dbiPhys;
    uint64_t cfgPhys;
    uint64_t parfPhys;
    uint32_t mem32Base;
    uint32_t mem32Size;
    uint32_t bcrReg;
    uint32_t gdscReg;
    uint32_t auxRcgReg;
    uint32_t pipeMuxReg;
    uint32_t pciePipeRcgReg;
    PcieClkVote clks[8];
};

static constexpr PcieTunnelHwCfg kPcieTunnelCfgs[3] = {
    // Port 0 (PCI0, Segment 0, 左上)
    {
        0u, 0x400000000ULL, 0x400100000ULL, 0x01C28000ULL,
        0x40000000u, 0x10000000u, 0xA0000u, 0xA0004u, 0xA0180u, 0x9F104u, 0x9F0E8u,
        {
            {0x9F048u, 0x52010u, 19u}, // usb4_0_phy_pcie_pipe
            {0xA02B4u, 0x52010u, 29u}, // cnoc_pcie_tunnel
            {0xA0044u, 0x52010u, 25u}, // pcie_0_pipe
            {0xA0034u, 0x52010u, 23u}, // pcie_0_cfg_ahb
            {0xA0038u, 0x52010u, 24u}, // pcie_0_aux
            {0xA0018u, 0x52010u, 20u}, // pcie_0_slv_q2a_axi
            {0xA001Cu, 0x52010u, 21u}, // pcie_0_slv_axi
            {0xA0028u, 0x52010u, 22u}, // pcie_0_mstr_axi
        }
    },
    // Port 1 (PCI1, Segment 1, 左下)
    {
        1u, 0x500000000ULL, 0x500100000ULL, 0x01C20000ULL,
        0x50000000u, 0x10000000u, 0x2C000u, 0x2C004u, 0x2C180u, 0x2B104u, 0x2B0E8u,
        {
            {0x2B048u, 0x52028u,  0u}, // usb4_1_phy_pcie_pipe
            {0x2C2B4u, 0x52010u, 30u}, // cnoc_pcie1_tunnel
            {0x2C044u, 0x52020u, 30u}, // pcie_1_pipe
            {0x2C034u, 0x52020u, 28u}, // pcie_1_cfg_ahb
            {0x2C038u, 0x52020u, 29u}, // pcie_1_aux
            {0x2C018u, 0x52020u, 25u}, // pcie_1_slv_q2a_axi
            {0x2C01Cu, 0x52020u, 26u}, // pcie_1_slv_axi
            {0x2C028u, 0x52020u, 27u}, // pcie_1_mstr_axi
        }
    },
    // Port 2 (PCI2, Segment 2, 右侧)
    {
        2u, 0x6000000000ULL, 0x6000100000ULL, 0x01C18000ULL,
        0x60000000u, 0x10000000u, 0x13000u, 0x13004u, 0x13180u, 0x11104u, 0x110E8u,
        {
            {0x11048u, 0x52028u,  1u}, // usb4_2_phy_pcie_pipe
            {0x132B4u, 0x52010u, 31u}, // cnoc_pcie2_tunnel
            {0x13044u, 0x52020u, 23u}, // pcie_2_pipe
            {0x13034u, 0x52020u, 21u}, // pcie_2_cfg_ahb
            {0x13038u, 0x52020u, 22u}, // pcie_2_aux
            {0x13018u, 0x52020u, 18u}, // pcie_2_slv_q2a_axi
            {0x1301Cu, 0x52020u, 19u}, // pcie_2_slv_axi
            {0x13028u, 0x52020u, 20u}, // pcie_2_mstr_axi
        }
    },
};

static constexpr PcieClkVote kSharedPcieClks[3] = {
    {0xA02B4u, 0x52010u, 29u}, // bit 8: gcc_cnoc_pcie_tunnel_clk (三口共享，必需)
    {0x10030u, 0x52000u, 20u}, // bit 9: gcc_cfg_noc_pcie_anoc_south_ahb_clk
    {0x10018u, 0x52028u, 12u}, // bit 10: gcc_cnoc_pcie_south_sf_axi_clk
};

inline const PcieTunnelHwCfg *pcieTunnelCfg(uint32_t portIdx)
{
    return (portIdx < 3u) ? &kPcieTunnelCfgs[portIdx] : nullptr;
}

struct NvmeEndpointInfo {
    bool     found = false;
    uint8_t  bus = 0u;
    uint8_t  dev = 0u;
    uint8_t  fn = 0u;
    uint16_t vendor = 0u;
    uint16_t device = 0u;
    uint32_t classRev = 0u;
    uint64_t bar0Phys = 0ULL;
    uint64_t bar0Size = 0ULL;
    uint8_t  pcieLinkSpeed = 0u;
    uint8_t  pcieLinkWidth = 0u;
};

struct PcieNodeCapDiag {
    uint8_t  bus = 0u;
    uint8_t  dev = 0u;
    uint8_t  fn = 0u;
    uint8_t  cap = 0u;
    uint32_t devCap = 0u;
    uint16_t preCtl = 0u;
    uint16_t postCtl = 0u;
};

struct PcieTunnelDiag {
    const char *step = "idle";
    int32_t  err = 0;
    uint32_t gdscr = 0u;
    uint32_t clkHaltMask = 0u;
    uint32_t pipeMux = 0xFFFFFFFFu;
    uint32_t rtrGate = 0xFFFFFFFFu;
    uint32_t rootVidDid = 0u;
    uint32_t rootHdr = 0u;
    uint32_t ltssm = 0u;
    uint32_t rootLnkSta = 0u;
    uint32_t rootF48 = 0u;
    uint32_t scanDevices = 0u;
    uint8_t  tunedMpsCode = 0u;
    uint8_t  tunedMrrsCode = 0u;
    uint8_t  tunedNodes = 0u;
    uint8_t  nodeCount = 0u;
    uint32_t pipeRcgPre = 0u;
    uint32_t pipeRcgPost = 0u;
    PcieNodeCapDiag nodes[8]{};
    bool     linkUp = false;
    NvmeEndpointInfo nvme{};
};

// 对齐计算辅助（纯函数，便于单测）
inline uint32_t alignUp32(uint32_t addr, uint32_t align)
{
    if (align == 0u) return addr;
    return (addr + align - 1u) & ~(align - 1u);
}

inline uint32_t computeRootMemWindowReg(uint32_t memBase, uint32_t memSize)
{
    const uint32_t memLimit = memBase + memSize - 1u;
    return ((memLimit >> 16) << 16) | ((memBase >> 16) & 0xFFFFu);
}

// 计算整条 PCIe 拓扑公共最大 MPS 编码（上限 2 = 512B，防越界）
inline uint8_t calcSafePcieMpsCode(const uint8_t *caps, size_t n)
{
    if (!caps || n == 0u) return 0u;
    uint8_t m = caps[0] & 7u;
    for (size_t i = 1u; i < n; ++i) {
        const uint8_t c = caps[i] & 7u;
        if (c < m) m = c;
    }
    return (m > 2u) ? 2u : m;
}

// 要求整条 PCIe 拓扑所有节点均支持 Extended Tag (DevCap bit 5) 才允许开启
inline bool allPcieNodesSupportExtTag(const uint32_t *devCaps, size_t n)
{
    if (!devCaps || n == 0u) return false;
    for (size_t i = 0u; i < n; ++i) {
        if ((devCaps[i] & (1u << 5)) == 0u) return false;
    }
    return true;
}

// 构造调优后的 PCIe DevCtl（低 16 位；调用方以 32 位写偏移 cap+8 高 16 位写 0，绝不误清 DevSta RW1C）
inline uint16_t buildTunedPcieDevCtl(uint16_t oldCtl, uint32_t devCap, uint8_t mpsCode,
                                     uint8_t mrrsCode, bool allowExtTag, bool allowRo)
{
    const uint8_t capMps = uint8_t(devCap & 7u);
    const uint8_t effMps = (mpsCode < capMps) ? mpsCode : capMps;
    const uint8_t effMrrs = uint8_t(mrrsCode & 7u);
    uint16_t ctl = oldCtl;
    ctl = uint16_t((ctl & ~(7u << 5)) | (uint16_t(effMps) << 5));
    ctl = uint16_t((ctl & ~(7u << 12)) | (uint16_t(effMrrs) << 12));
    if (allowRo) {
        ctl = uint16_t(ctl | (1u << 4)); // Relaxed Ordering
    } else {
        ctl = uint16_t(ctl & ~(1u << 4));
    }
    if (allowExtTag && (devCap & (1u << 5)) != 0u) {
        ctl = uint16_t(ctl | (1u << 8)); // Extended Tag Enable
    } else {
        ctl = uint16_t(ctl & ~(1u << 8));
    }
    return ctl;
}

#ifdef X1E_USB4_KERNEL

struct PcieTunnelMmio {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t size = 0u;

    bool open(uint64_t phys, uint32_t sz)
    {
        if (va) return true;
        auto *md = IOMemoryDescriptor::withPhysicalAddress(phys, sz, kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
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
        size = 0u;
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

    bool upd(uint32_t off, uint32_t mask, uint32_t val) const
    {
        const uint32_t old = rd(off);
        if (old == 0xFFFFFFFFu) return false;
        wr(off, (old & ~mask) | (val & mask));
        return (rd(off) & mask) == (val & mask);
    }
};

class X1EUsb4PcieTunnel {
public:
    PcieTunnelDiag diag{};

    bool isActive() const { return active_; }

    // 运行时安全热调 NVMe 端点 (03:00.0) MRRS (DevCtl[14:12])，保留 MPS/RO/ExtTag/NS 原值
    bool setNvmeMrrs(uint8_t mrrsCode)
    {
        if (!active_ || !diag.nvme.found || !cfgWin_.va || mrrsCode > 5u) return false;
        for (uint8_t i = 0u; i < diag.nodeCount; ++i) {
            auto &nd = diag.nodes[i];
            if (nd.bus == diag.nvme.bus && nd.dev == diag.nvme.dev && nd.fn == diag.nvme.fn && nd.cap != 0u) {
                const uint16_t cur = uint16_t(cfgRd32(nd.bus, nd.dev, nd.fn, uint16_t(nd.cap + 0x08u)) & 0xFFFFu);
                const uint16_t next = uint16_t((cur & ~(7u << 12)) | (uint16_t(mrrsCode) << 12));
                // 高 16 位写 0，绝不误清 DevSta RW1C 位
                cfgWr32(nd.bus, nd.dev, nd.fn, uint16_t(nd.cap + 0x08u), uint32_t(next));
                const uint16_t rb = uint16_t(cfgRd32(nd.bus, nd.dev, nd.fn, uint16_t(nd.cap + 0x08u)) & 0xFFFFu);
                nd.postCtl = rb;
                diag.tunedMrrsCode = uint8_t((rb >> 12) & 7u);
                IOLog("[x1e-usb4-pcie] nvme MRRS hot-tune %02x:%02x.%u devCtl=%#x->%#x(mrrs=%uB)\n",
                      nd.bus, nd.dev, nd.fn, unsigned(cur), unsigned(rb), 128u << diag.tunedMrrsCode);
                return true;
            }
        }
        return false;
    }

    // 仅释放 BCR、上电 GDSC、配置 AUX RCG、投票 8 路时钟并只读探测 rtr 0x82000（绝不触碰 DBI/PARF）
    template <class Bus>
    bool probeClocksOnly(Bus &bus, uint32_t portIdx)
    {
        diag = {};
        cfg_ = pcieTunnelCfg(portIdx);
        if (!cfg_ || !bus.gcc.va || !bus.rtr.va) {
            diag.step = "bad-cfg";
            diag.err = -1;
            return false;
        }
        diag.step = "gdsc";
        bus.gccWr(cfg_->bcrReg, bus.gccRd(cfg_->bcrReg) & ~1u);
        IOSleep(1u);
        bus.gccWr(cfg_->gdscReg, bus.gccRd(cfg_->gdscReg) & ~1u);
        bool gdscOn = false;
        for (unsigned i = 0u; i < 100u; ++i) {
            diag.gdscr = bus.gccRd(cfg_->gdscReg);
            if ((diag.gdscr & (1u << 31)) != 0u) { gdscOn = true; break; }
            IODelay(100u);
        }
        if (!gdscOn) {
            diag.err = -2;
            IOLog("[x1e-usb4-pcie] p%u GDSC timeout gdscr=%#x\n", portIdx, diag.gdscr);
            return false;
        }

        // AUX RCG -> BI_TCXO (src=0, div=0)
        bus.gccWr(cfg_->auxRcgReg + 4u, 0u);
        bus.gccWr(cfg_->auxRcgReg + 0u, 1u);
        for (unsigned i = 0u; i < 100u; ++i) {
            if ((bus.gccRd(cfg_->auxRcgReg) & 1u) == 0u) break;
            IODelay(5u);
        }

        // USB4 PHY PCIe PIPE RCG -> GPLL7 / 4 = 250 MHz (parent_map_5: src=2, hid_div=7)
        diag.pipeRcgPre = bus.gccRd(cfg_->pciePipeRcgReg + 4u);
        diag.pipeRcgPost = diag.pipeRcgPre;
        const uint32_t gpll7Mode = bus.gccRd(0x00007000u);
        if (gpll7Mode != 0xFFFFFFFFu && (gpll7Mode & (1u << 31)) != 0u) {
            bus.gccWr(cfg_->pciePipeRcgReg + 4u, (2u << 8) | 7u);
            bus.gccWr(cfg_->pciePipeRcgReg + 0u, 1u);
            for (unsigned i = 0u; i < 100u; ++i) {
                if ((bus.gccRd(cfg_->pciePipeRcgReg) & 1u) == 0u) break;
                IODelay(5u);
            }
            diag.pipeRcgPost = bus.gccRd(cfg_->pciePipeRcgReg + 4u);
        }

        diag.step = "clocks";
        diag.clkHaltMask = 0u;
        for (unsigned i = 0u; i < 11u; ++i) {
            const auto &c = (i < 8u) ? cfg_->clks[i] : kSharedPcieClks[i - 8u];
            bus.gccWr(c.voteReg, bus.gccRd(c.voteReg) | (1u << c.voteBit));
            bool on = false;
            for (unsigned t = 0u; t < 200u; ++t) {
                if ((bus.gccRd(c.haltReg) & (1u << 31)) == 0u) { on = true; break; }
                IODelay(10u);
            }
            if (!on) diag.clkHaltMask |= (1u << i);
        }
        static constexpr uint32_t kReqClkMask = 0x17Au; // 原 0x7Au + bit 8 (gcc_cnoc_pcie_tunnel_clk)
        diag.pipeMux = bus.gccRd(cfg_->pipeMuxReg);
        diag.rtrGate = bus.rtrRd(0x82000u);
        IOLog("[x1e-usb4-pcie] p%u clk-probe gdscr=%#x halt=%#x(req=%#x) pipeMux=%#x pipeRcg=%#x->%#x rtr82000=%#x\n",
              portIdx, diag.gdscr, diag.clkHaltMask, diag.clkHaltMask & kReqClkMask,
              diag.pipeMux, diag.pipeRcgPre, diag.pipeRcgPost, diag.rtrGate);
        if ((diag.clkHaltMask & kReqClkMask) != 0u) {
            diag.err = -20;
            IOLog("[x1e-usb4-pcie] p%u required clock still halted mask=%#x req=%#x\n",
                  portIdx, diag.clkHaltMask, diag.clkHaltMask & kReqClkMask);
            return false;
        }
        diag.step = "clk-ok";
        diag.err = 0;
        return true;
    }

    // 单步 412: 仅映射并只读 PARF (绝不碰 DBI/不写任何寄存器)
    template <class Bus>
    bool stepMapAndReadParf(Bus &bus, uint32_t portIdx)
    {
        cfg_ = pcieTunnelCfg(portIdx);
        if (!cfg_ || !bus.gcc.va || !bus.rtr.va) { diag.step = "bad-cfg"; diag.err = -1; return false; }
        diag.step = "map-parf";
        if (!parf_.open(cfg_->parfPhys, 0x8000u)) { diag.err = -3; return false; }
        active_ = true;
        const uint32_t p0 = parf_.rd(0x00u);
        const uint32_t p1b0 = parf_.rd(0x1B0u);
        const uint32_t p1000 = parf_.rd(0x1000u);
        diag.ltssm = p1b0;
        diag.step = "parf-ok";
        diag.err = 0;
        IOLog("[x1e-usb4-pcie] p%u parf-rd p0=%#x p1b0=%#x p1000=%#x\n", portIdx, p0, p1b0, p1000);
        return true;
    }

    // 单步 413: 仅映射 DBI (0x2000) 并只读 DBI 0x00/0x04/0x08/0x0C（cfgWin_ 延后至 416）
    template <class Bus>
    bool stepMapAndReadDbi(Bus &bus, uint32_t portIdx)
    {
        cfg_ = pcieTunnelCfg(portIdx);
        if (!cfg_ || !bus.gcc.va || !bus.rtr.va) { diag.step = "bad-cfg"; diag.err = -1; return false; }
        diag.step = "map-dbi";
        if (!dbi_.open(cfg_->dbiPhys, 0x2000u)) {
            diag.err = -3;
            return false;
        }
        active_ = true;
        IOLog("[x1e-usb4-pcie] p%u dbi mapped phys=%#llx\n",
              portIdx, static_cast<unsigned long long>(cfg_->dbiPhys));
        const uint32_t d0 = dbi_.rd(0x00u);
        const uint32_t d4 = dbi_.rd(0x04u);
        const uint32_t d8 = dbi_.rd(0x08u);
        const uint32_t dc = dbi_.rd(0x0Cu);
        diag.rootVidDid = d0;
        diag.rootHdr = dc;
        diag.step = "dbi-ok";
        diag.err = 0;
        IOLog("[x1e-usb4-pcie] p%u dbi-rd vid=%#x cmd=%#x cls=%#x hdr=%#x\n", portIdx, d0, d4, d8, dc);
        return true;
    }

    // 单步 414: 切入 Root Complex 模式
    template <class Bus>
    bool stepRcMode(Bus &bus, uint32_t portIdx)
    {
        if (!cfg_ || !parf_.va || !dbi_.va) { diag.step = "not-mapped"; diag.err = -3; return false; }
        diag.step = "rc-mode";
        diag.rootVidDid = dbi_.rd(0x00u);
        diag.rootHdr = dbi_.rd(0x0Cu);
        IOLog("[x1e-usb4-pcie] p%u pre-rc vid=%#x hdr=%#x\n", portIdx, diag.rootVidDid, diag.rootHdr);
        if (diag.rootVidDid != 0x011117CBu) {
            diag.err = -4;
            IOLog("[x1e-usb4-pcie] p%u unexpected root VID:DID=%#x\n", portIdx, diag.rootVidDid);
            return false;
        }
        if (((diag.rootHdr >> 16) & 0xFFu) != 1u) {
            (void)parf_.upd(0x1B0u, (1u << 8), 0u); // LTSSM disable
            bus.rtrWr(0x82000u, 1u);
            (void)bus.rtrRd(0x82000u);

            // 脉冲 GCC_PCIE_N_TUNNEL_BCR
            bus.gccWr(cfg_->bcrReg, 1u);
            IOSleep(5u);
            bus.gccWr(cfg_->bcrReg, 0u);
            IOSleep(5u);

            (void)parf_.upd(0x1000u, 0xFu, 4u); // DEVICE_TYPE = Root Complex (4)
            bus.rtrWr(0x82000u, 0u);
            (void)bus.rtrRd(0x82000u);
            IOSleep(5u);

            diag.rootVidDid = dbi_.rd(0x00u);
            diag.rootHdr = dbi_.rd(0x0Cu);
            if (diag.rootVidDid != 0x011117CBu || ((diag.rootHdr >> 16) & 0xFFu) != 1u) {
                diag.err = -5;
                IOLog("[x1e-usb4-pcie] p%u RC mode failed vid=%#x hdr=%#x\n", portIdx, diag.rootVidDid, diag.rootHdr);
                return false;
            }
        }
        diag.step = "rc-ok";
        diag.err = 0;
        IOLog("[x1e-usb4-pcie] p%u rc-ok vid=%#x hdr=%#x\n", portIdx, diag.rootVidDid, diag.rootHdr);
        return true;
    }

    // 单步 415: PARF / DBI 基础配置
    template <class Bus>
    bool stepParfDbiSetup(Bus & /*bus*/, uint32_t portIdx)
    {
        if (!cfg_ || !parf_.va || !dbi_.va) { diag.step = "not-mapped"; diag.err = -3; return false; }
        diag.step = "parf-dbi";
        const uint32_t dbiHi = uint32_t(cfg_->dbiPhys >> 32);
        const uint32_t memBase = cfg_->mem32Base;

        (void)parf_.upd(0x1B4u, 0xFFFu, 0xF40u);
        (void)parf_.upd(0x20u, (1u << 5), 0u);
        parf_.wr(0x350u, 0u);
        parf_.wr(0x354u, dbiHi);
        parf_.wr(0x634u, 0x1000u);
        parf_.wr(0x638u, dbiHi);
        parf_.wr(0x64Cu, 0xFFFFFFFFu);
        parf_.wr(0x650u, 0xFFFFFFFFu);
        parf_.wr(0x358u, 0u);
        parf_.wr(0x35Cu, 0x200u); // 规范值 0x200
        const uint32_t p35cRb = parf_.rd(0x35Cu);

        (void)dbi_.upd(0xB90u, 0x100u, 0x100u);
        (void)dbi_.upd(0x71Cu, 0xFFFF0000u, 0x04040000u);
        (void)dbi_.upd(0x8BCu, 1u, 1u);
        (void)dbi_.upd(0x08u, 0xFFFF0000u, 0x06040000u);
        (void)dbi_.upd(0x84u, 0x60u, 0x60u);
        (void)dbi_.upd(0x8BCu, 1u, 0u);
        (void)dbi_.upd(0x644u, 1u, 0u);
        (void)dbi_.upd(0x718u, 0x7C000u, 0x10000u);

        // Root Bus 0 -> Sec 1, Sub 15; 32-bit MEM window
        dbi_.wr(0x18u, 0x000F0100u);
        dbi_.wr(0x20u, computeRootMemWindowReg(memBase, cfg_->mem32Size));
        dbi_.wr(0x24u, 0x0000FFF0u);

        (void)dbi_.upd(0xFE4u, 1u, 1u);
        dbi_.wr(0x10u, 0u);
        dbi_.wr(0x14u, 0u);
        (void)dbi_.rd(0x14u);
        (void)dbi_.upd(0xFE4u, 1u, 0u);

        dbi_.wr(0x04u, (dbi_.rd(0x04u) & ~0x7u) | 0x6u);
        diag.step = "setup-ok";
        diag.err = 0;
        IOLog("[x1e-usb4-pcie] p%u setup-ok parf35c=%#x dbi04=%#x dbi18=%#x dbi20=%#x\n",
              portIdx, p35cRb, dbi_.rd(0x04u), dbi_.rd(0x18u), dbi_.rd(0x20u));
        return true;
    }

    // 单步 416: Router 0xE008 + LTSSM 训练到 L0 + ECAM/MEM32 iATU + PARF 0x360..0x3B4 + 拓扑扫描
    struct NoLateProbe { bool operator()() const { return false; } };

    template <class Bus, class Live = NoLateProbe>
    bool stepTrainAndScan(Bus &bus, uint32_t portIdx, Live live = Live{})
    {
        if (!cfg_ || !parf_.va || !dbi_.va) {
            diag.step = "not-mapped";
            diag.err = -3;
            return false;
        }
        if (!cfgWin_.va) {
            diag.step = "map-cfg";
            if (!cfgWin_.open(cfg_->cfgPhys, 0x400000u)) {
                diag.err = -3;
                return false;
            }
        }
        const uint32_t dbiHi = uint32_t(cfg_->dbiPhys >> 32);
        const uint32_t cfgLo = uint32_t(cfg_->cfgPhys & 0xFFFFFFFFULL);
        const uint32_t memBase = cfg_->mem32Base;
        const uint32_t memLimit = memBase + cfg_->mem32Size - 1u;

        diag.step = "train-reset";
        if (!routerResetReq(bus, 1u)) {
            IOLog("[x1e-usb4-pcie] p%u WARN router reset req bit1 failed r=%#x\n", portIdx, bus.rtrRd(0xE008u));
        }
        IOSleep(1u);
        if (!routerResetReq(bus, 2u)) {
            IOLog("[x1e-usb4-pcie] p%u WARN router reset req bit2 failed r=%#x\n", portIdx, bus.rtrRd(0xE008u));
        }
        IOSleep(20u);

        diag.step = "ltssm";
        parf_.wr(0x494u, 0u);
        parf_.wr(0x494u, 2u);
        parf_.wr(0x494u, 0u);
        parf_.wr(0x494u, 5u);
        (void)parf_.upd(0x1B0u, (1u << 8), (1u << 8)); // LTSSM enable

        for (unsigned i = 0u; i < 200u; ++i) {
            diag.rootF48 = dbi_.rd(0xF48u);
            if ((diag.rootF48 & 0x400u) != 0u) break;
            IOSleep(1u);
        }
        parf_.wr(0x494u, 0u);

        diag.linkUp = false;
        for (unsigned i = 0u; i < 500u; ++i) {
            diag.ltssm = parf_.rd(0x1B0u);
            if ((diag.ltssm & 0x3Fu) == 0x11u) { diag.linkUp = true; break; }
            IOSleep(1u);
        }
        const uint8_t rpPcieCap = findPcieCapDbi();
        if (rpPcieCap != 0u) diag.rootLnkSta = dbi_.rd(uint32_t(rpPcieCap) + 0x10u);

        IOLog("[x1e-usb4-pcie] p%u train linkUp=%d ltssm=%#x f48=%#x lnkSta=%#x clkHalt=%#x\n",
              portIdx, diag.linkUp ? 1 : 0, diag.ltssm, diag.rootF48, diag.rootLnkSta, diag.clkHaltMask);
        if (!diag.linkUp) {
            diag.err = -8;
            return false;
        }

        diag.step = "iatu-ecam";
        dbi_.wr(0x1008u, cfgLo);
        dbi_.wr(0x100Cu, dbiHi);
        dbi_.wr(0x1010u, cfgLo + 0xFFFFFu);
        dbi_.wr(0x1014u, 0x01000000u);
        dbi_.wr(0x1018u, 0u);
        dbi_.wr(0x1000u, 4u);
        dbi_.wr(0x1004u, 0x90000000u);
        dbi_.wr(0x1208u, cfgLo + 0x100000u);
        dbi_.wr(0x120Cu, dbiHi);
        dbi_.wr(0x1210u, cfgLo + 0x0FEFFFFFu);
        dbi_.wr(0x1214u, 0x02000000u);
        dbi_.wr(0x1218u, 0u);
        dbi_.wr(0x1200u, 5u);
        dbi_.wr(0x1204u, 0x90000000u);
        dbi_.wr(0x1408u, memBase);
        dbi_.wr(0x140Cu, 0u);
        dbi_.wr(0x1410u, memLimit);
        dbi_.wr(0x1420u, 0u);
        dbi_.wr(0x1414u, memBase);
        dbi_.wr(0x1418u, 0u);
        dbi_.wr(0x1400u, 0u);
        dbi_.wr(0x1404u, 0x80000000u);

        bool atuOk = false;
        uint32_t r0 = 0u, r1 = 0u, r2 = 0u;
        for (unsigned i = 0u; i < 10u; ++i) {
            r0 = dbi_.rd(0x1004u);
            r1 = dbi_.rd(0x1204u);
            r2 = dbi_.rd(0x1404u);
            if ((r0 & 0x90000000u) == 0x90000000u &&
                (r1 & 0x90000000u) == 0x90000000u) {
                atuOk = true;
                break;
            }
            IOSleep(5u);
        }
        IOLog("[x1e-usb4-pcie] p%u iATU r0=%#x r1=%#x r2=%#x\n", portIdx, r0, r1, r2);
        if (!atuOk) {
            diag.err = -6;
            return false;
        }
        if ((r2 & 0x80000000u) == 0u) {
            IOLog("[x1e-usb4-pcie] p%u NOTE iATU r2=%#x (using default MEM passthrough)\n", portIdx, r2);
        }

        const uint32_t parfWin[][2] = {
            {0x380u, 0u}, {0x360u, 0x1000u}, {0x364u, dbiHi},
            {0x370u, 0x1000u}, {0x374u, dbiHi},
            {0x388u, 0x000FFFFFu}, {0x390u, 0x008FEFFFu},
            {0x368u, 0x000FFFFFu}, {0x36Cu, dbiHi}, {0x378u, 0x000FFFFFu}, {0x37Cu, dbiHi},
            {0x398u, 0x101000u}, {0x39Cu, dbiHi}, {0x3A8u, 0x101000u}, {0x3ACu, dbiHi},
            {0x3A0u, 0x1FFFFFu}, {0x3A4u, dbiHi}, {0x3B0u, 0x1FFFFFu}, {0x3B4u, dbiHi},
        };
        for (unsigned i = 0u; i < sizeof(parfWin) / sizeof(parfWin[0]); ++i) {
            parf_.wr(parfWin[i][0], parfWin[i][1]);
        }
        (void)parf_.upd(0x00u, 0x44000000u, 0x44000000u);

        diag.step = "scan";
        diag.scanDevices = 0u;
        diag.tunedMpsCode = 0u;
        diag.tunedMrrsCode = 0u;
        diag.tunedNodes = 0u;
        diag.nvme = {};
        scannedCount_ = 0u;
        nextBus_ = 2u;
        nextMem_ = memBase;
        memEnd_ = memBase + cfg_->mem32Size;
        scanBus(1u);
        const uint8_t maxBus = (nextBus_ > 1u) ? uint8_t(nextBus_ - 1u) : 1u;
        dbi_.wr(0x18u, 0x00000100u | (uint32_t(maxBus) << 16));

        if (!diag.nvme.found && portIdx <= 1u && cfg_->portIndex == portIdx)
            probeLateAsmNvme(live);
        if (!diag.nvme.found) {
            diag.step = "no-nvme";
            diag.err = -9;
            IOLog("[x1e-usb4-pcie] p%u scanned %u dev(s), no NVMe endpoint found\n", portIdx, diag.scanDevices);
            return false;
        }

        tunePcieTopology(portIdx);

        diag.step = "ready";
        diag.err = 0;
        IOLog("[x1e-usb4-pcie] p%u NVMe %02x:%02x.%u vid=%#x did=%#x bar0=%#llx(+%#llx) link=Gen%u x%u\n",
              portIdx, diag.nvme.bus, diag.nvme.dev, diag.nvme.fn,
              diag.nvme.vendor, diag.nvme.device,
              static_cast<unsigned long long>(diag.nvme.bar0Phys),
              static_cast<unsigned long long>(diag.nvme.bar0Size),
              unsigned(diag.nvme.pcieLinkSpeed), unsigned(diag.nvme.pcieLinkWidth));
        return true;
    }

    template <class Bus, class Live = NoLateProbe>
    bool bringUpAndScan(Bus &bus, uint32_t portIdx, Live live = Live{})
    {
        teardown(bus);
        if (!probeClocksOnly(bus, portIdx)) return false;
        if (diag.rtrGate > 1u) {
            diag.step = "gate-busy";
            diag.err = -21;
            IOLog("[x1e-usb4-pcie] p%u rtr 0x82000=%#x (>1), refusing DBI/PARF\n", portIdx, diag.rtrGate);
            return false;
        }
        if (!stepMapAndReadParf(bus, portIdx) ||
            !stepMapAndReadDbi(bus, portIdx) ||
            !stepRcMode(bus, portIdx) ||
            !stepParfDbiSetup(bus, portIdx)) {
            teardown(bus);
            return false;
        }
        return stepTrainAndScan(bus, portIdx, live);
    }

    template <class Bus>
    void teardown(Bus &bus)
    {
        if (dbi_.va) dbi_.wr(0x04u, dbi_.rd(0x04u) & ~0x7u);
        if (parf_.va) (void)parf_.upd(0x1B0u, (1u << 8), 0u);
        // 绝不带着 GCC_PCIE_N_TUNNEL_BCR 断言退出（避免红线 GDSC 卡死！）
        if (cfg_ && bus.gcc.va) {
            bus.gccWr(cfg_->bcrReg, 1u);
            IOSleep(5u);
            bus.gccWr(cfg_->bcrReg, 0u);
            IOSleep(5u);
        }
        cfgWin_.close();
        parf_.close();
        dbi_.close();
        active_ = false;
        curCfgCtrl1_ = 0xFFFFFFFFu;
        curCfgTarget_ = 0xFFFFFFFFu;
    }

private:
    struct ScannedPciDev {
        uint8_t bus = 0u;
        uint8_t dev = 0u;
        uint8_t fn = 0u;
        uint8_t pcieCap = 0u;
        bool asmBridge = false;
    };
    const PcieTunnelHwCfg *cfg_ = nullptr;
    PcieTunnelMmio dbi_{}, cfgWin_{}, parf_{};
    bool active_ = false;
    uint32_t curCfgCtrl1_ = 0xFFFFFFFFu;
    uint32_t curCfgTarget_ = 0xFFFFFFFFu;
    uint8_t  nextBus_ = 2u;
    uint32_t nextMem_ = 0u;
    uint32_t memEnd_ = 0u;
    ScannedPciDev scanned_[16]{};
    uint32_t scannedCount_ = 0u;

    template <class Bus>
    bool routerResetReq(Bus &bus, uint32_t bit)
    {
        const uint32_t old = bus.rtrRd(0xE008u);
        if ((old & 3u) != 0u || old == 0xFFFFFFFFu) return false;
        bus.rtrWr(0xE008u, old | bit);
        for (unsigned i = 0u; i < 20u; ++i) {
            const uint32_t v = bus.rtrRd(0xE008u);
            if (v == 0xFFFFFFFFu) return false;
            if ((v & bit) == 0u) return true;
            IOSleep(1u);
        }
        return false;
    }

    uint8_t findPcieCapDbi() const
    {
        uint8_t ptr = uint8_t(dbi_.rd(0x34u) & 0xFFu);
        for (unsigned i = 0u; i < 48u && ptr >= 0x40u && (ptr & 3u) == 0u; ++i) {
            const uint32_t cap = dbi_.rd(ptr);
            if ((cap & 0xFFu) == 0x10u) return ptr;
            ptr = uint8_t((cap >> 8) & 0xFFu);
        }
        return 0u;
    }

    uint8_t findPcieCapCfg(uint8_t bus, uint8_t dev, uint8_t fn)
    {
        uint8_t ptr = uint8_t(cfgRd32(bus, dev, fn, 0x34u) & 0xFFu);
        for (unsigned i = 0u; i < 48u && ptr >= 0x40u && (ptr & 3u) == 0u; ++i) {
            const uint32_t cap = cfgRd32(bus, dev, fn, ptr);
            if ((cap & 0xFFu) == 0x10u) return ptr;
            ptr = uint8_t((cap >> 8) & 0xFFu);
        }
        return 0u;
    }

    // 本轮先只做只读快照（绝不改写 DevCtl），将 4 节点真实 DevCap/DevCtl 保存至 diag.nodes[] 供 sysctl 永久查看
    void tunePcieTopology(uint32_t portIdx)
    {
        diag.nodeCount = 0u;
        diag.tunedNodes = 0u;
        uint8_t n = 0u;

        const uint8_t rpCap = findPcieCapDbi();
        if (rpCap != 0u && n < 8u) {
            const uint32_t dc = dbi_.rd(uint32_t(rpCap) + 0x04u);
            const uint16_t ct = uint16_t(dbi_.rd(uint32_t(rpCap) + 0x08u) & 0xFFFFu);
            if (dc != 0xFFFFFFFFu) {
                diag.nodes[n++] = PcieNodeCapDiag{ 0u, 0u, 0u, rpCap, dc, ct, ct };
                IOLog("[x1e-usb4-pcie] p%u cap-snap 00:00.0 cap=%#x devCap=%#x devCtl=%#x(mps=%uB mrrs=%uB extTag=%u ro=%u ns=%u maxMps=%uB)\n",
                      portIdx, unsigned(rpCap), dc, unsigned(ct),
                      128u << ((ct >> 5) & 7u), 128u << ((ct >> 12) & 7u),
                      (ct >> 8) & 1u, (ct >> 4) & 1u, (ct >> 11) & 1u,
                      128u << (dc & 7u));
            }
        }

        for (uint32_t i = 0u; i < scannedCount_ && n < 8u; ++i) {
            const auto &sd = scanned_[i];
            if (sd.pcieCap == 0u) continue;
            const uint32_t dc = cfgRd32(sd.bus, sd.dev, sd.fn, uint16_t(sd.pcieCap + 0x04u));
            const uint16_t ct = uint16_t(cfgRd32(sd.bus, sd.dev, sd.fn, uint16_t(sd.pcieCap + 0x08u)) & 0xFFFFu);
            if (dc == 0xFFFFFFFFu) continue;
            diag.nodes[n++] = PcieNodeCapDiag{ sd.bus, sd.dev, sd.fn, sd.pcieCap, dc, ct, ct };
            IOLog("[x1e-usb4-pcie] p%u cap-snap %02x:%02x.%u cap=%#x devCap=%#x devCtl=%#x(mps=%uB mrrs=%uB extTag=%u ro=%u ns=%u maxMps=%uB)\n",
                  portIdx, sd.bus, sd.dev, sd.fn, unsigned(sd.pcieCap), dc, unsigned(ct),
                  128u << ((ct >> 5) & 7u), 128u << ((ct >> 12) & 7u),
                  (ct >> 8) & 1u, (ct >> 4) & 1u, (ct >> 11) & 1u,
                  128u << (dc & 7u));
            if (diag.nvme.found && sd.bus == diag.nvme.bus && sd.dev == diag.nvme.dev && sd.fn == diag.nvme.fn) {
                diag.tunedMpsCode = uint8_t((ct >> 5) & 7u);
                diag.tunedMrrsCode = uint8_t((ct >> 12) & 7u);
            }
        }

        diag.nodeCount = n;
        diag.tunedNodes = 0u;
    }

    bool programCfgAtu(uint8_t bus, uint8_t dev, uint8_t fn)
    {
        if (!cfg_ || !dbi_.va) return false;
        const uint32_t ctrl1 = (bus == 1u) ? 4u : 5u; // CFG0 for bus 1, CFG1 for bus >= 2
        const uint32_t target = (uint32_t(bus) << 24) | (uint32_t(dev) << 19) | (uint32_t(fn) << 16);
        if (ctrl1 == curCfgCtrl1_ && target == curCfgTarget_) return true;

        const uint32_t cfgLo = uint32_t(cfg_->cfgPhys & 0xFFFFFFFFULL);
        const uint32_t cfgHi = uint32_t(cfg_->cfgPhys >> 32);
        dbi_.wr(0x1004u, 0u);
        dbi_.wr(0x1008u, cfgLo);
        dbi_.wr(0x100Cu, cfgHi);
        dbi_.wr(0x1010u, cfgLo + 0xFFFFFu);
        dbi_.wr(0x1020u, cfgHi);
        dbi_.wr(0x1014u, target);
        dbi_.wr(0x1018u, 0u);
        dbi_.wr(0x1000u, ctrl1);
        dbi_.wr(0x1004u, 0x80000000u);
        for (unsigned i = 0u; i < 20u; ++i) {
            if ((dbi_.rd(0x1004u) & 0x80000000u) != 0u) {
                curCfgCtrl1_ = ctrl1;
                curCfgTarget_ = target;
                return true;
            }
            IODelay(50u);
        }
        return false;
    }

    uint32_t ecamOffset(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off) const
    {
        if (bus < 1u || bus > 4u || dev >= 32u || fn >= 8u || off > 0xFFCu) return 0xFFFFFFFFu;
        return (uint32_t(bus - 1u) << 20) | (uint32_t(dev) << 15) | (uint32_t(fn) << 12) | uint32_t(off & 0xFFCu);
    }

    uint32_t cfgRd32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off)
    {
        const uint32_t eoff = ecamOffset(bus, dev, fn, off);
        if (eoff == 0xFFFFFFFFu) return 0xFFFFFFFFu;
        return cfgWin_.rd(eoff);
    }

    void cfgWr32(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, uint32_t val)
    {
        const uint32_t eoff = ecamOffset(bus, dev, fn, off);
        if (eoff == 0xFFFFFFFFu) return;
        cfgWin_.wr(eoff, val);
    }

    void cfgWr16(uint8_t bus, uint8_t dev, uint8_t fn, uint16_t off, uint16_t val)
    {
        const uint16_t aligned = off & ~uint16_t(3u);
        uint32_t w = cfgRd32(bus, dev, fn, aligned);
        const uint32_t shift = (off & 2u) ? 16u : 0u;
        w = (w & ~(0xFFFFu << shift)) | (uint32_t(val) << shift);
        cfgWr32(bus, dev, fn, aligned, w);
    }

    uint32_t allocMem(uint32_t size, uint32_t align)
    {
        const uint32_t a = alignUp32(nextMem_, align);
        if (a < nextMem_ || size == 0u || size > memEnd_ || a > memEnd_ - size) return 0u;
        nextMem_ = a + size;
        return a;
    }

    void configureNvme(uint8_t bus, uint8_t dev, uint8_t fn, uint32_t id, uint32_t classRev)
    {
        // 探测 64-bit / 32-bit BAR0 大小
        const uint32_t origLo = cfgRd32(bus, dev, fn, 0x10u);
        const bool is64 = ((origLo & 0x6u) == 0x4u);
        cfgWr32(bus, dev, fn, 0x10u, 0xFFFFFFFFu);
        const uint32_t maskLo = cfgRd32(bus, dev, fn, 0x10u) & ~0xFu;
        cfgWr32(bus, dev, fn, 0x10u, origLo);
        if (maskLo == 0u || maskLo == 0xFFFFFFF0u) return;
        const uint32_t size = (~maskLo) + 1u;
        const uint32_t barAlign = (size < 0x1000u) ? 0x1000u : size;
        const uint32_t barAddr = allocMem(barAlign, barAlign);
        if (barAddr == 0u) return;
        cfgWr32(bus, dev, fn, 0x10u, barAddr);
        if (is64) cfgWr32(bus, dev, fn, 0x14u, 0u);
        // 使能 MEM | BUS MASTER | INTX_DISABLE
        cfgWr16(bus, dev, fn, 0x04u, 0x0406u);

        uint8_t ptr = uint8_t(cfgRd32(bus, dev, fn, 0x34u) & 0xFFu);
        uint8_t spd = 0u, wid = 0u;
        for (unsigned s = 0u; s < 32u && ptr >= 0x40u && (ptr & 3u) == 0u; ++s) {
            const uint32_t cap = cfgRd32(bus, dev, fn, ptr);
            if ((cap & 0xFFu) == 0x10u) {
                const uint32_t lnkSta = cfgRd32(bus, dev, fn, uint16_t(ptr + 0x10u)) >> 16;
                spd = uint8_t(lnkSta & 0xFu);
                wid = uint8_t((lnkSta >> 4) & 0x3Fu);
                break;
            }
            ptr = uint8_t((cap >> 8) & 0xFFu);
        }
        diag.nvme.found = true;
        diag.nvme.bus = bus;
        diag.nvme.dev = dev;
        diag.nvme.fn = fn;
        diag.nvme.vendor = uint16_t(id & 0xFFFFu);
        diag.nvme.device = uint16_t(id >> 16);
        diag.nvme.classRev = classRev;
        diag.nvme.bar0Phys = barAddr;
        diag.nvme.bar0Size = barAlign;
        diag.nvme.pcieLinkSpeed = spd;
        diag.nvme.pcieLinkWidth = wid;
    }

    // The initial scan closes both empty bridge windows to a single MiB.
    // A late endpoint must fit that reservation. Never reopen either bridge.
    const char *asmRouteFault()
    {
        if ((parf_.rd(0x1b0u) & 0x3fu) != 0x11u) return "root-ltssm";
        if ((dbi_.rd(0x18u) & 0xffffffu) != 0x030100u) return "root-route";
        constexpr uint32_t mask = 0xfff0fff0u;
        const uint32_t win = computeRootMemWindowReg(cfg_->mem32Base, 0x100000u);
        for (uint8_t b = 1; b <= 2u; ++b) {
            const uint32_t route = b | ((b + 1u) << 8) | (3u << 16);
            if (cfgRd32(b, 0, 0, 0) != 0x24631b21u ||
                (cfgRd32(b, 0, 0, 8) >> 8) != 0x060400u ||
                ((cfgRd32(b, 0, 0, 0x0cu) >> 16) & 0x7fu) != 1u) return "bridge-id";
            if ((cfgRd32(b, 0, 0, 0x18u) & 0xffffffu) != route) return "bridge-route";
            if ((cfgRd32(b, 0, 0, 0x20u) & mask) != (win & mask)) return "bridge-window";
        }
        return nullptr;
    }

    // Only P0/P1 with exactly 01:00.0 and 02:00.0 ASMedia bridges, no endpoint.
    // No BAR sizing, writes, rescans, resets or retraining while waiting.
    template <class Live>
    void probeLateAsmNvme(Live live)
    {
        if (diag.nvme.found || diag.scanDevices != 2u || scannedCount_ != 2u || nextBus_ != 4u ||
            !cfg_ || cfg_->portIndex > 1u || nextMem_ != cfg_->mem32Base + 0x100000u) return;
        for (unsigned i = 0; i < 2u; ++i) {
            const auto &n = scanned_[i];
            if (!n.asmBridge || n.bus != i + 1u || n.dev || n.fn) return;
        }
        if (!live()) return;
        IOLog("[x1e-usb4-pcie] ASM empty 01/02:00.0, polling 03:00.0 p%u\n", cfg_->portIndex);
        diag.step = "asm-wait";
        uint32_t seen = 0u, rev = 0u, lastId = 0u, bridgeLink = 0u;
        for (unsigned i = 1u; i <= 30u; ++i) {
            IOSleep(50u);
            if (!live()) return;
            if (const char *why = asmRouteFault()) {
                IOLog("[x1e-usb4-pcie] ASM wait stopped at poll %u: %s\n", i, why);
                return;
            }
            if ((i == 1u || i == 30u) && scanned_[1].pcieCap)
                bridgeLink = cfgRd32(2, 0, 0, uint16_t(scanned_[1].pcieCap + 0x10u));
            const uint32_t id = cfgRd32(3, 0, 0, 0);
            lastId = id;
            if (!seen && (id == 0xffffffffu || !id || id == 0xffff0001u)) continue;
            const uint32_t vendor = id & 0xffffu;
            if (vendor <= 1u || vendor == 0xffffu || (seen && id != seen)) {
                IOLog("[x1e-usb4-pcie] ASM poll=%u unstable id=%#x prev=%#x\n", i, id, seen);
                return;
            }
            const uint32_t cls = cfgRd32(3, 0, 0, 8);
            const uint32_t hdr = (cfgRd32(3, 0, 0, 0x0cu) >> 16) & 0xffu;
            if ((cls >> 8) != 0x010802u || hdr || (seen && cls != rev)) {
                IOLog("[x1e-usb4-pcie] ASM rejected poll=%u id=%#x cls=%#x hdr=%#x\n", i, id, cls, hdr);
                return;
            }
            if (!seen) { seen = id; rev = cls; continue; }


            const uint8_t cap = findPcieCapCfg(3, 0, 0);
            if (!live()) return;
            const char *why = asmRouteFault();
            if (why || cfgRd32(3, 0, 0, 0) != id || cfgRd32(3, 0, 0, 8) != cls ||
                ((cfgRd32(3, 0, 0, 0x0cu) >> 16) & 0xffu) || cfgRd32(3, 0, 0, 0x10u) == 0xffffffffu) {
                IOLog("[x1e-usb4-pcie] ASM commit cancelled: %s\n", why ? why : "leaf-changed");
                return;
            }
            // Commit the one stable leaf through the normal endpoint path once.
            const uint32_t end = memEnd_;
            memEnd_ = nextMem_;
            nextMem_ = cfg_->mem32Base;
            configureNvme(3, 0, 0, id, cls);
            nextMem_ = memEnd_;
            memEnd_ = end;
            ++diag.scanDevices;
            scanned_[scannedCount_++] = ScannedPciDev{3, 0, 0, cap, false};
            IOLog("[x1e-usb4-pcie] ASM 03:00.0 id=%#x poll=%u configured=%u\n",
                  id, i, unsigned(diag.nvme.found));
            return;
        }
        IOLog("[x1e-usb4-pcie] ASM wait expired after 30 polls id=%#x bridgeLnk=%#x\n",
              lastId, bridgeLink);
    }

    // The SSD behind a Thunderbolt 3 controller leaves reset only when the tunnel is up. Wait for the link of a downstream port,
    // unless its slot is empty.
    void waitPortLink(uint8_t bus, uint8_t dev, uint8_t fn)
    {
        const uint8_t cap = findPcieCapCfg(bus, dev, fn);
        if (!cap) return;
        const uint32_t flags = cfgRd32(bus, dev, fn, cap) >> 16;
        if (((flags >> 4) & 15u) != 6u || !(cfgRd32(bus, dev, fn, uint16_t(cap + 0x0Cu)) & (1u << 20))) return;
        if ((flags & 0x100u) && !(cfgRd32(bus, dev, fn, uint16_t(cap + 0x18u)) & (1u << 22))) return;
        unsigned ms = 0u;
        uint32_t link = 0u;
        for (; ms < 1000u; ms += 10u) {
            link = cfgRd32(bus, dev, fn, uint16_t(cap + 0x10u));
            if (link & (1u << 29)) break;
            IOSleep(10u);
        }
        if (link & (1u << 29)) IOSleep(100u);
        IOLog("[x1e-usb4-pcie] port %02x:%02x.%u link=%#x after %u ms\n", bus, dev, fn, link >> 16, ms);
    }

    void scanBus(uint8_t bus)
    {
        if (bus > 4u) return;
        const uint8_t maxDev = (bus == 1u) ? 1u : 32u;
        for (uint8_t dev = 0u; dev < maxDev; ++dev) {
            const uint32_t id0 = cfgRd32(bus, dev, 0u, 0x00u);
            if (id0 == 0xFFFFFFFFu || id0 == 0u) continue;
            const uint8_t hdr0 = uint8_t((cfgRd32(bus, dev, 0u, 0x0Cu) >> 16) & 0xFFu);
            const uint8_t maxFn = (hdr0 & 0x80u) ? 8u : 1u;
            for (uint8_t fn = 0u; fn < maxFn; ++fn) {
                const uint32_t id = (fn == 0u) ? id0 : cfgRd32(bus, dev, fn, 0x00u);
                if (id == 0xFFFFFFFFu || id == 0u) continue;
                diag.scanDevices++;
                const uint32_t classRev = cfgRd32(bus, dev, fn, 0x08u);
                const uint8_t hdrType = uint8_t((cfgRd32(bus, dev, fn, 0x0Cu) >> 16) & 0x7Fu);
                const uint32_t classCode = classRev >> 8;

                if (scannedCount_ < 16u) {
                    scanned_[scannedCount_++] = ScannedPciDev{
                        bus, dev, fn, findPcieCapCfg(bus, dev, fn),
                        id == 0x24631b21u && classCode == 0x060400u && hdrType == 1u };
                }

                IOLog("[x1e-usb4-pcie] scan %02x:%02x.%u vid=%04x did=%04x class=%06x hdr=%u\n",
                      bus, dev, fn, id & 0xFFFFu, id >> 16, classCode, hdrType);

                if (hdrType == 1u && nextBus_ <= 4u) {
                    const uint8_t sec = nextBus_++;
                    const uint32_t bridgeMemStart = alignUp32(nextMem_, 0x100000u);
                    nextMem_ = bridgeMemStart;
                    cfgWr32(bus, dev, fn, 0x18u, uint32_t(bus) | (uint32_t(sec) << 8) | (15u << 16));
                    cfgWr32(bus, dev, fn, 0x20u, computeRootMemWindowReg(bridgeMemStart, memEnd_ - bridgeMemStart));
                    cfgWr32(bus, dev, fn, 0x24u, 0x0000FFF0u);
                    cfgWr16(bus, dev, fn, 0x04u, 0x0006u);
                    if (id != 0x24631b21u) waitPortLink(bus, dev, fn);
                    scanBus(sec);
                    const uint8_t sub = uint8_t(nextBus_ - 1u);
                    cfgWr32(bus, dev, fn, 0x18u, uint32_t(bus) | (uint32_t(sec) << 8) | (uint32_t(sub) << 16));
                    uint32_t bridgeEnd = alignUp32(nextMem_, 0x100000u);
                    if (bridgeEnd <= bridgeMemStart) bridgeEnd = bridgeMemStart + 0x100000u;
                    if (bridgeEnd > memEnd_) bridgeEnd = memEnd_;
                    cfgWr32(bus, dev, fn, 0x20u, computeRootMemWindowReg(bridgeMemStart, bridgeEnd - bridgeMemStart));
                    nextMem_ = bridgeEnd;
                } else if (hdrType == 0u && classCode == 0x010802u && !diag.nvme.found) {
                    configureNvme(bus, dev, fn, id, classRev);
                }
            }
        }
    }
};

#endif // X1E_USB4_KERNEL

} // namespace x1e_usb4
