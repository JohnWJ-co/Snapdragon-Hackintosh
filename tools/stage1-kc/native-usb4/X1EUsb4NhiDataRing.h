/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4NhiDataRing.h: 高通 X1E80100 USB4 NHI Ring 1 Frame Mode 数据通道运行时。
 * 纯 C++17，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 依据 refs/freebsd_thunderbolt/sys/dev/thunderbolt/nhi_reg.h (BSD-2-Clause-FreeBSD)。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1EUsb4NhiRuntime.h"

namespace x1e_usb4 {

static constexpr uint32_t kRing1Index      = 1u;
static constexpr uint32_t kRing1Depth      = 1024u;
static constexpr uint32_t kRing1BufStride  = 4096u;
static constexpr uint32_t kRing1RxBufSize  = 4096u; // USB4 规范中 0 代表 4096 B，避免 X1E NHI 按 64B 对齐截断至 4032 B
static constexpr uint32_t kRing1TxMaxSize  = 4092u; // TX 保持 12-bit 非零安全上限
// ThunderboltIP 回退分片为 1514 B（MTU 1500），加协议头共 1526 B。
// 实测 4092 B 大帧在丢包时会触发对端 Mac 的 dart-acio panic。推断丢失 EOF 后，
// 对端 NHI 可能把相邻两帧写入同一个 4 KiB 缓冲，因此默认和回退分片都要能容纳两帧。
static constexpr uint16_t kRing1TxFragPayload = 1514u;
static constexpr uint32_t kRing1TxMaxFrags    = 16u;  // 每个 TSO 包最多 16 片（与 Mac 自身 ~12–16 片同量级）
static constexpr uint32_t kRing1SofEofMask = (1u << (16u + 1u)) | (1u << 2u); // SOF=PDF 1, EOF=PDF 2
static constexpr uint32_t kNhiIrqRx1Bit    = 1u << 4; // hop_count=3 时 RX Ring 1 = bit 4
// USB4 Host Interface 端到端流控（E2E）位，依据 refs/freebsd_thunderbolt nhi_reg.h
// (TX_TABLE_E2E / RX_TABLE_E2E = bit 28) 与 Linux nhi_regs.h (REG_RX_OPTIONS_E2E_HOP = bits 22:12) 规格。
//   TX Ring 置 E2E：只有收到对端 RX Ring 发回的 credit 才发包，杜绝灌爆对端 RX Ring；
//   RX Ring 置 E2E + TX HopID：本端按空闲描述符经该 TX HopID 向对端回授 credit。
static constexpr uint32_t kNhiTableE2E        = 1u << 28;
static constexpr uint32_t kNhiRxE2eHopShift   = 12u;
static constexpr uint32_t kNhiRxE2eHopMask    = 0x7FFu << kNhiRxE2eHopShift;

struct NhiDataRingStats {
    uint32_t txPkts = 0u;
    uint32_t rxPkts = 0u;
    uint32_t rxDrops = 0u;
    uint32_t rxCrcErr = 0u;
    uint32_t rxOverrun = 0u;
    uint32_t txFull = 0u;
};

// Bus 契约:
//   nhiRd(off), nhiWr(off, val)
//   dataTxDesc(i), dataRxDesc(i) -> ControlDescriptor*
//   dataTxBuf(i), dataRxBuf(i)   -> uint8_t* (4096 B)
//   dataTxBufIova(i), dataRxBufIova(i) -> uint64_t
//   dataTxRingIova(), dataRxRingIova() -> uint64_t
//   cleanCache(ptr, len), invCache(ptr, len)
//   cleanCacheNoBarrier(ptr, len), invCacheNoBarrier(ptr, len), dmaBarrier(), udelay(us)

// 无锁单生产者单消费者队列（双核 RX 解耦：收割线程写入 -> 协议栈注入线程批量消费）
template <class Slot, uint32_t Capacity>
struct SpscRing {
    static_assert((Capacity & (Capacity - 1u)) == 0u && Capacity >= 2u, "Capacity must be power of 2");
    static constexpr uint32_t kMask = Capacity - 1u;
    alignas(64) volatile uint32_t prod = 0u;
    alignas(64) volatile uint32_t cons = 0u;
    Slot slots[Capacity]{};

    void reset()
    {
        __atomic_store_n(&prod, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&cons, 0u, __ATOMIC_RELEASE);
    }

    uint32_t size() const
    {
        const uint32_t p = __atomic_load_n(&prod, __ATOMIC_ACQUIRE);
        const uint32_t c = __atomic_load_n(&cons, __ATOMIC_ACQUIRE);
        return p - c;
    }

    bool isEmpty() const
    {
        return __atomic_load_n(&prod, __ATOMIC_ACQUIRE) == __atomic_load_n(&cons, __ATOMIC_ACQUIRE);
    }

    bool isFull() const
    {
        return size() >= Capacity;
    }

    Slot *acquireWrite()
    {
        const uint32_t p = __atomic_load_n(&prod, __ATOMIC_RELAXED);
        const uint32_t c = __atomic_load_n(&cons, __ATOMIC_ACQUIRE);
        if ((p - c) >= Capacity) return nullptr;
        return &slots[p & kMask];
    }

    void commitWrite()
    {
        const uint32_t p = __atomic_load_n(&prod, __ATOMIC_RELAXED);
        __atomic_store_n(&prod, p + 1u, __ATOMIC_RELEASE);
    }

    Slot *acquireRead()
    {
        const uint32_t c = __atomic_load_n(&cons, __ATOMIC_RELAXED);
        const uint32_t p = __atomic_load_n(&prod, __ATOMIC_ACQUIRE);
        if (c == p) return nullptr;
        return &slots[c & kMask];
    }

    void commitRead()
    {
        const uint32_t c = __atomic_load_n(&cons, __ATOMIC_RELAXED);
        __atomic_store_n(&cons, c + 1u, __ATOMIC_RELEASE);
    }
};

struct RxSmallSlot {
    uint16_t len;
    uint8_t data[4096];
};

struct RxBigSlot {
    uint32_t len;
    uint8_t data[65536];
};

struct RxDeliveryRing {
    static constexpr uint32_t kSmallCap = 256u; // 1 MiB
    static constexpr uint32_t kBigCap   = 32u;  // 2 MiB
    SpscRing<RxSmallSlot, kSmallCap> small{};
    SpscRing<RxBigSlot, kBigCap> big{};

    void reset()
    {
        small.reset();
        big.reset();
    }
};
template <class Bus>
class NhiDataRing {
    Bus &bus_;
    uint32_t txPi_ = 0u;
    uint32_t txCi_ = 0u;
    uint32_t rxCi_ = 0u;
    uint32_t ovfLogCnt_ = 0u;
    uint32_t crcLogCnt_ = 0u;
    bool started_ = false;
    bool e2e_ = false;
    NhiDataRingStats stats_{};

public:
    explicit NhiDataRing(Bus &bus) : bus_(bus) {}

    bool isStarted() const { return started_; }
    bool e2eEnabled() const { return started_ && e2e_; }
    // 发送侧仍有未被硬件消费的描述符数（E2E credit 饥饿时会持续 >0）
    uint32_t txInFlight()
    {
        if (!started_) return 0u;
        txCi_ = bus_.nhiRd(kNhiTxRingBase + kRing1Index * 0x10u + 0x8u) & 0xFFFFu;
        return (txPi_ + kRing1Depth - txCi_) % kRing1Depth;
    }
    const NhiDataRingStats &stats() const { return stats_; }

    // e2e=true 时 TX/RX 双向启用端到端流控；e2eTxHop 为本端 TX Ring 的 HopID（credit 回授走这条路径）
    int32_t start(bool e2e = false, uint8_t e2eTxHop = uint8_t(kRing1Index))
    {
        if (started_) return 0;
        const uint32_t txRegBase = kNhiTxRingBase + kRing1Index * 0x10u;
        const uint32_t rxRegBase = kNhiRxRingBase + kRing1Index * 0x10u;
        const uint32_t txTblBase = kNhiTxTableBase + kRing1Index * 0x20u;
        const uint32_t rxTblBase = kNhiRxTableBase + kRing1Index * 0x20u;

        // 若 Ring 1 已被占用则拒绝覆盖
        if ((bus_.nhiRd(txTblBase) | bus_.nhiRd(rxTblBase)) & kNhiTableValid)
            return -2;

        // 初始化描述符
        for (uint32_t i = 0; i < kRing1Depth; ++i) {
            *bus_.dataTxDesc(i) = {};
            ControlDescriptor *rx = bus_.dataRxDesc(i);
            if (!rx->prepare(bus_.dataRxBufIova(i), false)) return -3;
        }
        bus_.cleanCache(bus_.dataTxDesc(0), kRing1Depth * sizeof(ControlDescriptor));
        bus_.cleanCache(bus_.dataRxDesc(0), kRing1Depth * sizeof(ControlDescriptor));

        // 编程 TX/RX Ring 1 (Frame Mode: 不置 kNhiTableRaw)
        const uint64_t txPa = bus_.dataTxRingIova();
        const uint64_t rxPa = bus_.dataRxRingIova();
        bus_.nhiWr(txRegBase + 0x0u, uint32_t(txPa));
        bus_.nhiWr(txRegBase + 0x4u, uint32_t(txPa >> 32));
        bus_.nhiWr(txRegBase + 0xCu, kRing1Depth);
        bus_.nhiWr(txTblBase + 0x4u, 0u);

        bus_.nhiWr(rxRegBase + 0x0u, uint32_t(rxPa));
        bus_.nhiWr(rxRegBase + 0x4u, uint32_t(rxPa >> 32));
        bus_.nhiWr(rxRegBase + 0xCu, ((kRing1RxBufSize & 0xFFFu) << 16) | kRing1Depth);
        bus_.nhiWr(rxTblBase + 0x4u, kRing1SofEofMask);

        bus_.nhiWr(txTblBase, kNhiTableValid);
        bus_.nhiWr(rxTblBase, kNhiTableValid);
        // 与 USB4 规范 / Linux tb_ring_start() 同序：Valid 置位后再打开 E2E
        e2e_ = e2e;
        if (e2e) {
            bus_.nhiWr(txTblBase, kNhiTableValid | kNhiTableE2E);
            bus_.nhiWr(rxTblBase, kNhiTableValid | kNhiTableE2E |
                                  ((uint32_t(e2eTxHop) << kNhiRxE2eHopShift) & kNhiRxE2eHopMask));
        }

        txPi_ = 0u;
        txCi_ = 0u;
        rxCi_ = 0u;
        bus_.nhiWr(txRegBase + 0x8u, 0u);
        bus_.nhiWr(rxRegBase + 0x8u, kRing1Depth - 1u);
        started_ = true;
        return 0;
    }

    void stop(bool routerAccessible = true)
    {
        if (!started_) return;
        started_ = false;
        e2e_ = false;
        if (!routerAccessible) return;
        const uint32_t txRegBase = kNhiTxRingBase + kRing1Index * 0x10u;
        const uint32_t rxRegBase = kNhiRxRingBase + kRing1Index * 0x10u;
        const uint32_t txTblBase = kNhiTxTableBase + kRing1Index * 0x20u;
        const uint32_t rxTblBase = kNhiRxTableBase + kRing1Index * 0x20u;
        bus_.nhiWr(txTblBase, 0u);
        bus_.nhiWr(rxTblBase, 0u);
        bus_.nhiWr(txRegBase + 0xCu, 0u);
        bus_.nhiWr(rxRegBase + 0xCu, 0u);
        (void)bus_.nhiRd(kNhiDmaMisc);
    }

    // 零中间拷贝发送 Frame Mode 数据帧（writer 直接原地写入 DMA 缓冲）
    template <class Writer>
    bool sendFrameWithWriter(uint16_t len, Writer &&writer, uint8_t sof = 1u, uint8_t eof = 2u)
    {
        if (!started_ || len == 0u || len > kRing1TxMaxSize) return false;
        const uint32_t txRegBase = kNhiTxRingBase + kRing1Index * 0x10u;
        const uint32_t nextPi = (txPi_ + 1u) % kRing1Depth;
        if (nextPi == txCi_) {
            bool hasSpace = false;
            for (unsigned w = 0u; w < 200u; ++w) {
                txCi_ = bus_.nhiRd(txRegBase + 0x8u) & 0xFFFFu;
                if (nextPi != txCi_) { hasSpace = true; break; }
                bus_.udelay(2u);
            }
            if (!hasSpace) {
                stats_.txFull++;
                return false;
            }
        }
        const uint32_t slot = txPi_;
        uint8_t *dst = bus_.dataTxBuf(slot);
        if (!writer(dst)) return false;
        bus_.cleanCache(dst, len);

        ControlDescriptor *tx = bus_.dataTxDesc(slot);
        if (!tx->prepare(bus_.dataTxBufIova(slot), true)) return false;
        tx->bytes[8]  = uint8_t(len & 0xFFu);
        tx->bytes[9]  = uint8_t(((eof & 0x0Fu) << 4) | ((len >> 8) & 0x0Fu));
        tx->bytes[10] = uint8_t(0xC0u | (sof & 0x0Fu)); // IE | RS | SOF
        tx->bytes[11] = 0u;
        bus_.cleanCache(tx, sizeof(ControlDescriptor));

        txPi_ = nextPi;
        bus_.nhiWr(txRegBase + 0x8u, txPi_ << 16);
        stats_.txPkts++;
        return true;
    }

    // 发送一个 Frame Mode 数据帧（最大 4092 B，默认 SOF=1, EOF=2）
    bool sendFrame(const uint8_t *buf, uint16_t len, uint8_t sof = 1u, uint8_t eof = 2u)
    {
        if (!buf) return false;
        return sendFrameWithWriter(len, [&](uint8_t *dst) {
            memcpy(dst, buf, len);
            return true;
        }, sof, eof);
    }

    // 真正零中间拷贝分片发送 ThunderboltIP 大帧：
    //   1) 原子检查槽位防半帧；
    //   2) 每片原地写 12B 头 + copyChunk 直写 DMA buffer；
    //   3) 全部分片写完后调用 finalizeSlot0 原地回填第 0 片校验和，仅清刷第 0 片；
    //   4) 全部 cleanCacheNoBarrier 完成后仅执行 1 次 dmaBarrier() + 1 次 TX 门铃！
    template <class CopyChunkFn, class FinalizeHdrFn>
    bool sendMultiTbIpScatter(uint32_t ethLen, uint16_t frameId,
                              CopyChunkFn &&copyChunk, FinalizeHdrFn &&finalizeSlot0,
                              uint16_t fragPayloadMax = kRing1TxFragPayload, uint8_t sof = 1u, uint8_t eof = 2u)
    {
        static constexpr uint32_t kHdrSize = 12u;
        if (!started_ || ethLen < 14u || ethLen > 65535u ||
            fragPayloadMax < 64u || (kHdrSize + uint32_t(fragPayloadMax)) > kRing1TxMaxSize)
            return false;
        const uint32_t fcnt = (ethLen + fragPayloadMax - 1u) / fragPayloadMax;
        if (fcnt == 0u || fcnt >= kRing1Depth) return false;

        const uint32_t txRegBase = kNhiTxRingBase + kRing1Index * 0x10u;
        uint32_t used = (txPi_ + kRing1Depth - txCi_) % kRing1Depth;
        uint32_t freeSlots = (kRing1Depth - 1u) - used;
        if (freeSlots < fcnt) {
            bool hasSpace = false;
            for (unsigned w = 0u; w < 200u; ++w) {
                txCi_ = bus_.nhiRd(txRegBase + 0x8u) & 0xFFFFu;
                used = (txPi_ + kRing1Depth - txCi_) % kRing1Depth;
                freeSlots = (kRing1Depth - 1u) - used;
                if (freeSlots >= fcnt) { hasSpace = true; break; }
                bus_.udelay(2u);
            }
            if (!hasSpace) {
                stats_.txFull++;
                return false;
            }
        }

        uint32_t startPi = txPi_;
        uint32_t off = 0u;
        uint8_t *slot0Dst = nullptr;
        uint16_t slot0Chunk = 0u;
        uint16_t slot0Aligned = 0u;
        for (uint32_t fidx = 0u; fidx < fcnt; ++fidx) {
            const uint32_t rem = ethLen - off;
            const uint16_t chunk = uint16_t(rem < fragPayloadMax ? rem : fragPayloadMax);
            const uint32_t total = kHdrSize + chunk;
            const uint16_t aligned = uint16_t((total + 3u) & ~3u);
            const uint32_t slot = (startPi + fidx) % kRing1Depth;
            uint8_t *dst = bus_.dataTxBuf(slot);

            dst[0]  = uint8_t(chunk & 0xFFu);
            dst[1]  = uint8_t((chunk >> 8) & 0xFFu);
            dst[2]  = 0u;
            dst[3]  = 0u;
            dst[4]  = uint8_t(fidx & 0xFFu);
            dst[5]  = uint8_t((fidx >> 8) & 0xFFu);
            dst[6]  = uint8_t(frameId & 0xFFu);
            dst[7]  = uint8_t((frameId >> 8) & 0xFFu);
            dst[8]  = uint8_t(fcnt & 0xFFu);
            dst[9]  = uint8_t((fcnt >> 8) & 0xFFu);
            dst[10] = uint8_t((fcnt >> 16) & 0xFFu);
            dst[11] = uint8_t((fcnt >> 24) & 0xFFu);
            if (!copyChunk(fidx, off, dst + kHdrSize, chunk))
                return false; // 尚未推进 txPi_ 与门铃，原子失败
            if (aligned > total) memset(dst + total, 0, aligned - total);
            if (fidx == 0u) {
                slot0Dst = dst;
                slot0Chunk = chunk;
                slot0Aligned = aligned;
            } else {
                bus_.cleanCacheNoBarrier(dst, aligned);
            }
            off += chunk;
        }
        finalizeSlot0(slot0Dst + kHdrSize, slot0Chunk);
        bus_.cleanCacheNoBarrier(slot0Dst, slot0Aligned);

        off = 0u;
        for (uint32_t fidx = 0u; fidx < fcnt; ++fidx) {
            const uint32_t rem = ethLen - off;
            const uint16_t chunk = uint16_t(rem < fragPayloadMax ? rem : fragPayloadMax);
            const uint16_t aligned = uint16_t((kHdrSize + chunk + 3u) & ~3u);
            const uint32_t slot = (startPi + fidx) % kRing1Depth;
            ControlDescriptor *tx = bus_.dataTxDesc(slot);
            if (!tx->prepare(bus_.dataTxBufIova(slot), true)) return false;
            tx->bytes[8]  = uint8_t(aligned & 0xFFu);
            tx->bytes[9]  = uint8_t(((eof & 0x0Fu) << 4) | ((aligned >> 8) & 0x0Fu));
            tx->bytes[10] = uint8_t(0xC0u | (sof & 0x0Fu)); // IE | RS | SOF
            tx->bytes[11] = 0u;
            bus_.cleanCacheNoBarrier(tx, sizeof(ControlDescriptor));
            off += chunk;
        }
        txPi_ = (startPi + fcnt) % kRing1Depth;
        stats_.txPkts += fcnt;
        bus_.dmaBarrier();
        bus_.nhiWr(txRegBase + 0x8u, txPi_ << 16);
        return true;
    }

    // 多片发送 ThunderboltIP 大帧（委托给零拷贝单屏障单门铃路径）
    bool sendMultiTbIpFrame(const uint8_t *eth, uint32_t ethLen, uint16_t frameId,
                            uint16_t fragPayloadMax = kRing1TxFragPayload, uint8_t sof = 1u, uint8_t eof = 2u)
    {
        if (!eth) return false;
        return sendMultiTbIpScatter(
            ethLen, frameId,
            [&](uint32_t, uint32_t off, uint8_t *dst, uint16_t chunk) {
                memcpy(dst, eth + off, chunk);
                return true;
            },
            [](uint8_t *, uint16_t) {},
            fragPayloadMax, sof, eof);
    }

    // 两阶段微批单屏障 RX 收割：
    //   阶段 1：扫描最多 32 个 DONE 描述符并批量 invCacheNoBarrier(载荷)
    //   阶段 2：整批仅 1 次 dmaBarrier()
    //   阶段 3：顺序回调（中途 shouldStop() 命中则未处理槽位不推进 rxCi_、无损留待下轮），批量重装填并单次写门铃
    template <class Callback, class OvfCallback, class StopPred>
    unsigned pollRxDiagStop(Callback &&onFrame, OvfCallback &&onOvf, StopPred &&shouldStop, unsigned maxFrames = kRing1Depth)
    {
        if (!started_) return 0u;
        static constexpr unsigned kMicroBatch = 32u;
        struct RxItem {
            uint32_t slot;
            uint16_t rawLen;
            uint16_t len;
            uint8_t flags;
            uint8_t sof;
            uint8_t eof;
            bool needLog;
        };
        RxItem batch[kMicroBatch];
        const uint32_t rxRegBase = kNhiRxRingBase + kRing1Index * 0x10u;
        unsigned count = 0u;
        while (count < maxFrames && !shouldStop()) {
            unsigned batchCnt = 0u;
            uint32_t scanIdx = rxCi_;
            unsigned tmpCrcLog = crcLogCnt_;
            unsigned tmpOvfLog = ovfLogCnt_;
            const unsigned limit = (maxFrames - count < kMicroBatch) ? (maxFrames - count) : kMicroBatch;
            while (batchCnt < limit) {
                ControlDescriptor *rx = bus_.dataRxDesc(scanIdx);
                bus_.invCacheNoBarrier(rx, sizeof(ControlDescriptor));
                const uint8_t flags = rx->bytes[10];
                if (!(flags & 0x20u)) break; // DONE
                const uint16_t rawLen = rx->length();
                const uint16_t len = (rawLen == 0u) ? uint16_t(kRing1RxBufSize) : rawLen;
                const uint8_t sof = uint8_t(flags & 0x0Fu);
                const uint8_t eof = uint8_t((rx->bytes[9] >> 4) & 0x0Fu);
                const bool crcErr = (flags & 0x10u) != 0u;
                const bool overrun = (flags & 0x40u) != 0u;
                bool needLog = false;
                if (crcErr) {
                    if (tmpCrcLog < 4u) {
                        tmpCrcLog++;
                        needLog = true;
                        bus_.invCacheNoBarrier(bus_.dataRxBuf(scanIdx), (len <= 64u) ? len : 64u);
                    }
                } else if (overrun) {
                    if (tmpOvfLog < 8u) {
                        tmpOvfLog++;
                        needLog = true;
                        bus_.invCacheNoBarrier(bus_.dataRxBuf(scanIdx), (len <= 64u) ? len : 64u);
                    }
                } else if (len > 0u && len <= kRing1RxBufSize) {
                    bus_.invCacheNoBarrier(bus_.dataRxBuf(scanIdx), len);
                }
                batch[batchCnt++] = RxItem{scanIdx, rawLen, len, flags, sof, eof, needLog};
                scanIdx = (scanIdx + 1u) % kRing1Depth;
            }
            if (batchCnt == 0u) break;
            bus_.dmaBarrier(); // 整批仅 1 次缓存失效屏障

            unsigned consumed = 0u;
            uint32_t lastConsumed = 0u;
            for (unsigned i = 0u; i < batchCnt; ++i) {
                if (shouldStop()) break;
                const RxItem &it = batch[i];
                const bool crcErr = (it.flags & 0x10u) != 0u;
                const bool overrun = (it.flags & 0x40u) != 0u;
                if (crcErr) {
                    stats_.rxCrcErr++;
                    stats_.rxDrops++;
                    if (it.needLog && crcLogCnt_ < 4u) {
                        crcLogCnt_++;
                        onOvf(it.flags, it.rawLen, it.sof, it.eof, bus_.dataRxBuf(it.slot), it.len);
                    }
                } else if (overrun) {
                    stats_.rxOverrun++;
                    stats_.rxDrops++;
                    if (it.needLog && ovfLogCnt_ < 8u) {
                        ovfLogCnt_++;
                        onOvf(it.flags, it.rawLen, it.sof, it.eof, bus_.dataRxBuf(it.slot), it.len);
                    }
                } else if (it.len > 0u && it.len <= kRing1RxBufSize) {
                    stats_.rxPkts++;
                    onFrame(bus_.dataRxBuf(it.slot), it.len, it.sof, it.eof);
                } else {
                    stats_.rxDrops++;
                }

                ControlDescriptor *rx = bus_.dataRxDesc(it.slot);
                (void)rx->prepare(bus_.dataRxBufIova(it.slot), false);
                bus_.cleanCacheNoBarrier(rx, sizeof(ControlDescriptor));
                lastConsumed = it.slot;
                rxCi_ = (it.slot + 1u) % kRing1Depth;
                consumed++;
                count++;
            }
            if (consumed > 0u) {
                bus_.dmaBarrier();
                bus_.nhiWr(rxRegBase + 0x8u, lastConsumed);
            }
        }
        return count;
    }

    template <class Callback, class OvfCallback>
    unsigned pollRxDiag(Callback &&onFrame, OvfCallback &&onOvf, unsigned maxFrames = kRing1Depth)
    {
        return pollRxDiagStop(onFrame, onOvf, []() { return false; }, maxFrames);
    }

    template <class Callback>
    unsigned pollRx(Callback &&onFrame, unsigned maxFrames = kRing1Depth)
    {
        return pollRxDiag(onFrame, [](uint8_t, uint16_t, uint8_t, uint8_t, const uint8_t *, uint16_t) {}, maxFrames);
    }
};

} // namespace x1e_usb4
