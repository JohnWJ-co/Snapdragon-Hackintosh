/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4NhiRuntime.h: 高通 X1E80100 USB4 NHI Ring 0 控制通道运行时（纯 C++17，无内核依赖）。
 *
 * 依据 refs/freebsd_thunderbolt/sys/dev/thunderbolt/nhi_reg.h (BSD-2-Clause-FreeBSD)
 * 与 research/2026-12-19-usb4-r1/spec-r1.md § 4 实现。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "X1EUsb4Ctl.h"
#include "X1EUsb4Nhi.h"

namespace x1e_usb4 {

// NHI MMIO 相对 Router + 0x3F000
static constexpr uint32_t kNhiTxRingBase     = 0x00000u;
static constexpr uint32_t kNhiRxRingBase     = 0x08000u;
static constexpr uint32_t kNhiTxTableBase    = 0x19800u;
static constexpr uint32_t kNhiRxTableBase    = 0x29800u;
static constexpr uint32_t kNhiIrqPending     = 0x37800u;
static constexpr uint32_t kNhiIrqPending1    = 0x37804u;
static constexpr uint32_t kNhiIrqAck         = 0x37808u;
static constexpr uint32_t kNhiIrqAck1        = 0x3780Cu;
static constexpr uint32_t kNhiIrqMask        = 0x38208u;
static constexpr uint32_t kNhiIrqMask1       = 0x3820Cu;
static constexpr uint32_t kNhiIrqEnable      = 0x38210u;
static constexpr uint32_t kNhiCaps           = 0x39640u;
static constexpr uint32_t kNhiDmaMisc        = 0x39864u;

static constexpr uint32_t kNhiDmaMiscNoClear = 1u << 17;
static constexpr uint32_t kNhiTableRaw       = 1u << 30;
static constexpr uint32_t kNhiTableValid     = 1u << 31;

static constexpr uint32_t kRing0Depth        = 16u;
static constexpr uint32_t kRing0BufSize      = 256u;

struct NhiRing0Stats {
    uint32_t txCount = 0;
    uint32_t txRawCount = 0;
    uint32_t txHpAck = 0;
    uint32_t txXdomain = 0;
    uint32_t rxCount = 0;
    uint32_t rxUnhandled = 0;
    uint32_t rxHotplug = 0;
    uint32_t rxXdomainReq = 0;
    uint32_t rxXdomainResp = 0;
    uint32_t lastEventPdf = 0;
    uint32_t lastEventLen = 0;
    uint32_t lastEventWords[4] = {};
    uint32_t lastErrPdf = 0;
    uint32_t lastErrLen = 0;
    uint32_t lastErrWords[4] = {};
    uint32_t irqPendingLast = 0;
    uint32_t errors = 0;
    uint32_t timeouts = 0;
};

struct RxPacket {
    uint8_t  pdf = 0;
    uint16_t len = 0;
    uint8_t  data[kRing0BufSize] = {};
};

// Bus 契约:
//   nhiRd(off), nhiWr(off, val)
//   txDesc(i), rxDesc(i) -> ControlDescriptor*
//   txBuf(i),  rxBuf(i)  -> uint8_t* (256B)
//   txBufIova(i), rxBufIova(i) -> uint64_t (<4GiB, 256B对齐)
//   txRingIova(), rxRingIova() -> uint64_t (<4GiB)
//   cleanCache(ptr, len), invCache(ptr, len), udelay(us)
template <class Bus>
class NhiControlChannel {
    Bus &bus_;
    uint32_t txPi_ = 0;
    uint32_t rxCi_ = 0;
    uint8_t  seq_ = 0;
    bool     started_ = false;
    NhiRing0Stats stats_{};

public:
    explicit NhiControlChannel(Bus &bus) : bus_(bus) {}

    const NhiRing0Stats &stats() const { return stats_; }
    bool isStarted() const { return started_; }

    int32_t start()
    {
        if (started_) return 0;
        const uint32_t caps = bus_.nhiRd(kNhiCaps);
        if (caps != 3u) return -1;
        // 拒绝已被占用的 Ring
        for (uint32_t i = 0; i < 3u; ++i) {
            if ((bus_.nhiRd(kNhiTxTableBase + i * 32u) |
                 bus_.nhiRd(kNhiRxTableBase + i * 32u)) & kNhiTableValid)
                return -2;
        }
        // 关闭读清并屏蔽/确认所有旧中断（含 IMC1/ISC1）
        const uint32_t misc = bus_.nhiRd(kNhiDmaMisc);
        bus_.nhiWr(kNhiDmaMisc, misc | kNhiDmaMiscNoClear);
        bus_.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqMask1, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqAck, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqAck1, 0xFFFFFFFFu);
        (void)bus_.nhiRd(kNhiDmaMisc);

        // 初始化描述符内存
        for (uint32_t i = 0; i < kRing0Depth; ++i) {
            *bus_.txDesc(i) = {};
            ControlDescriptor *rx = bus_.rxDesc(i);
            if (!rx->prepare(bus_.rxBufIova(i), false)) return -3;
        }
        bus_.cleanCache(bus_.txDesc(0), kRing0Depth * sizeof(ControlDescriptor));
        bus_.cleanCache(bus_.rxDesc(0), kRing0Depth * sizeof(ControlDescriptor));

        // 编程 TX/RX Ring 0
        const uint64_t txPa = bus_.txRingIova();
        const uint64_t rxPa = bus_.rxRingIova();
        bus_.nhiWr(kNhiTxRingBase + 0x0u, uint32_t(txPa));
        bus_.nhiWr(kNhiTxRingBase + 0x4u, uint32_t(txPa >> 32));
        bus_.nhiWr(kNhiTxRingBase + 0xCu, kRing0Depth);
        bus_.nhiWr(kNhiTxTableBase + 0x4u, 0u);

        bus_.nhiWr(kNhiRxRingBase + 0x0u, uint32_t(rxPa));
        bus_.nhiWr(kNhiRxRingBase + 0x4u, uint32_t(rxPa >> 32));
        bus_.nhiWr(kNhiRxRingBase + 0xCu, (kRing0BufSize << 16) | kRing0Depth);
        bus_.nhiWr(kNhiRxTableBase + 0x4u, 0xFFFFFFFFu); // SOF/EOF 全接收

        bus_.nhiWr(kNhiTxTableBase, kNhiTableRaw | kNhiTableValid);
        bus_.nhiWr(kNhiRxTableBase, kNhiTableRaw | kNhiTableValid);

        // 预投递 kRing0Depth - 1 个 RX 描述符
        txPi_ = 0;
        rxCi_ = 0;
        bus_.nhiWr(kNhiTxRingBase + 0x8u, 0u);
        bus_.nhiWr(kNhiRxRingBase + 0x8u, kRing0Depth - 1u);
        started_ = true;
        return 0;
    }

    void stop(bool routerAccessible = true)
    {
        if (!started_) return;
        started_ = false;
        if (!routerAccessible) return; // A clock failure leaves only the software state to clear.
        bus_.nhiWr(kNhiIrqMask, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqMask1, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqAck, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiIrqAck1, 0xFFFFFFFFu);
        bus_.nhiWr(kNhiTxTableBase, 0u);
        bus_.nhiWr(kNhiRxTableBase, 0u);
        bus_.nhiWr(kNhiTxRingBase + 0xCu, 0u);
        bus_.nhiWr(kNhiRxRingBase + 0xCu, 0u);
        (void)bus_.nhiRd(kNhiDmaMisc);
    }

    void recordEvent(uint8_t pdf, const uint8_t *buf, unsigned len)
    {
        stats_.rxUnhandled++;
        if (pdf == 5u) stats_.rxHotplug++;
        else if (pdf == 6u) stats_.rxXdomainReq++;
        else if (pdf == 7u) stats_.rxXdomainResp++;
        stats_.lastEventPdf = pdf;
        stats_.lastEventLen = len;
        for (unsigned i = 0; i < 4u; ++i)
            stats_.lastEventWords[i] = (len >= (i + 1u) * 4u) ? readBE(buf + i * 4u) : 0u;
    }

    // ingress: the adapter of the answering router that the request came in through.
    bool readConfig(ConfigRead req, uint32_t *out, uint32_t timeoutUs = 500000u, uint8_t *ingress = nullptr)
    {
        if (!started_ || !out) return false;
        req.sequence = seq_;
        seq_ = uint8_t((seq_ + 1u) & 3u);
        uint8_t frame[16] = {};
        if (!req.encode(frame)) { stats_.errors++; return false; }

        // 准备 TX 描述符与缓冲
        const uint32_t tIdx = txPi_;
        uint8_t *tbuf = bus_.txBuf(tIdx);
        for (unsigned i = 0; i < 16u; ++i) tbuf[i] = frame[i];
        bus_.cleanCache(tbuf, kRing0BufSize);

        ControlDescriptor *td = bus_.txDesc(tIdx);
        if (!td->prepare(bus_.txBufIova(tIdx), true)) { stats_.errors++; return false; }
        td->bytes[8] = 16u;
        td->bytes[9] = 0x10u; // EOF = PDF_READ (1)
        td->bytes[10] = 0xC1u; // IE | RS | SOF=PDF_READ(1)
        bus_.cleanCache(td, sizeof(ControlDescriptor));

        txPi_ = (txPi_ + 1u) % kRing0Depth;
        bus_.nhiWr(kNhiTxRingBase + 0x8u, txPi_ << 16);
        stats_.txCount++;

        // 轮询 RX 环等待匹配的 READ 响应（允许跳过 unsolicited 通知包）
        // 自适应步长：前 10 次 5us（降低正常 ConfigRead 延迟），之后 50us
        uint32_t waitedUs = 0u;
        for (uint32_t p = 0u; waitedUs < timeoutUs; ++p) {
            const uint32_t pending = bus_.nhiRd(kNhiIrqPending);
            if (pending) {
                stats_.irqPendingLast = pending;
                bus_.nhiWr(kNhiIrqAck, pending);
            }
            ControlDescriptor *rd = bus_.rxDesc(rxCi_);
            bus_.invCache(rd, sizeof(ControlDescriptor));
            if (rd->bytes[10] & 0x20u) { // DONE
                uint8_t *rbuf = bus_.rxBuf(rxCi_);
                bus_.invCache(rbuf, kRing0BufSize);
                const unsigned len = rd->length();
                const unsigned pdf = rd->pdf();
                const uint8_t flags = rd->bytes[10];
                const uint32_t curSlot = rxCi_;
                rxCi_ = (rxCi_ + 1u) % kRing0Depth;
                stats_.rxCount++;

                bool matched = false;
                if (!(flags & 0x50u) && len <= kRing0BufSize && pdf == 1u) {
                    uint8_t from = 0;
                    if (req.decode(1u, rbuf, len, out, req.words, from)) {
                        matched = true;
                        if (ingress) *ingress = from;
                    }
                } else if (pdf != 1u) {
                    recordEvent(uint8_t(pdf), rbuf, len);
                }

                // 归还 RX 描述符给硬件
                rd->prepare(bus_.rxBufIova(curSlot), false);
                bus_.cleanCache(rd, sizeof(ControlDescriptor));
                bus_.nhiWr(kNhiRxRingBase + 0x8u, curSlot);

                if (matched) return true;
                if (pdf == 1u) { stats_.errors++; return false; }
                continue;
            }
            const uint32_t stepUs = (p < 10u) ? 5u : 50u;
            bus_.udelay(stepUs);
            waitedUs += stepUs;
        }
        stats_.timeouts++;
        return false;
    }

    // 供后续 R2/R6 使用：写配置空间（PDF_WRITE = 2）
    bool writeConfig(uint64_t route, Space space, uint8_t adapter, uint16_t offset,
                     const uint32_t *words, uint8_t count, uint32_t timeoutUs = 500000u)
    {
        if (!started_ || !words || !count || count > 60u) return false;
        const uint8_t seq = seq_;
        seq_ = uint8_t((seq_ + 1u) & 3u);
        const uint32_t bytes = 16u + 4u * uint32_t(count);
        const uint32_t tIdx = txPi_;
        uint8_t *tbuf = bus_.txBuf(tIdx);
        writeBE(tbuf + 0, uint32_t(route >> 32));
        writeBE(tbuf + 4, uint32_t(route));
        const uint32_t attr = offset | (uint32_t(count) << 13) | (uint32_t(adapter) << 19) |
                              (uint32_t(space) << 25) | (uint32_t(seq) << 27);
        writeBE(tbuf + 8, attr);
        for (uint8_t i = 0; i < count; ++i) writeBE(tbuf + 12 + 4u * i, words[i]);
        writeBE(tbuf + bytes - 4u, crc32c(tbuf, bytes - 4u));
        bus_.cleanCache(tbuf, kRing0BufSize);

        ControlDescriptor *td = bus_.txDesc(tIdx);
        if (!td->prepare(bus_.txBufIova(tIdx), true)) { stats_.errors++; return false; }
        td->bytes[8] = uint8_t(bytes & 0xFFu);
        td->bytes[9] = uint8_t(0x20u | ((bytes >> 8) & 0x0Fu)); // EOF = PDF_WRITE (2)
        td->bytes[10] = 0xC2u; // IE | RS | SOF=PDF_WRITE(2)
        bus_.cleanCache(td, sizeof(ControlDescriptor));

        txPi_ = (txPi_ + 1u) % kRing0Depth;
        bus_.nhiWr(kNhiTxRingBase + 0x8u, txPi_ << 16);
        stats_.txCount++;

        const uint32_t stepUs = 50u;
        const uint32_t maxPolls = (timeoutUs + stepUs - 1u) / stepUs;
        for (uint32_t p = 0; p < maxPolls; ++p) {
            const uint32_t pending = bus_.nhiRd(kNhiIrqPending);
            if (pending) {
                stats_.irqPendingLast = pending;
                bus_.nhiWr(kNhiIrqAck, pending);
            }
            ControlDescriptor *rd = bus_.rxDesc(rxCi_);
            bus_.invCache(rd, sizeof(ControlDescriptor));
            if (rd->bytes[10] & 0x20u) {
                uint8_t *rbuf = bus_.rxBuf(rxCi_);
                bus_.invCache(rbuf, kRing0BufSize);
                const unsigned len = rd->length();
                const unsigned pdf = rd->pdf();
                const uint32_t curSlot = rxCi_;
                rxCi_ = (rxCi_ + 1u) % kRing0Depth;
                stats_.rxCount++;
                bool ok = false;
                if (pdf == 2u && len == 16u && crc32c(rbuf, 12u) == readBE(rbuf + 12u) &&
                    readBE(rbuf) == (0x80000000u | uint32_t(route >> 32)) &&
                    readBE(rbuf + 4u) == uint32_t(route)) {
                    ok = true;
                } else if (pdf != 2u) {
                    recordEvent(uint8_t(pdf), rbuf, len);
                    if (pdf == 3u && len >= 12u) {
                        stats_.lastErrPdf = pdf;
                        stats_.lastErrLen = len;
                        for (unsigned i = 0; i < 4u; ++i)
                            stats_.lastErrWords[i] = (len >= (i + 1u) * 4u) ? readBE(rbuf + i * 4u) : 0u;
                        const uint32_t ev = stats_.lastErrWords[2] & 0xFFu;
                        if (ev != 0x07u) { // 非 Hotplug ACK，即 TB_CFG_ERR_* 错误通知
                            rd->prepare(bus_.rxBufIova(curSlot), false);
                            bus_.cleanCache(rd, sizeof(ControlDescriptor));
                            bus_.nhiWr(kNhiRxRingBase + 0x8u, curSlot);
                            stats_.errors++;
                            return false;
                        }
                    }
                }
                rd->prepare(bus_.rxBufIova(curSlot), false);
                bus_.cleanCache(rd, sizeof(ControlDescriptor));
                bus_.nhiWr(kNhiRxRingBase + 0x8u, curSlot);
                if (ok) return true;
                if (pdf == 2u) { stats_.errors++; return false; }
                continue;
            }
            bus_.udelay(stepUs);
        }
        stats_.timeouts++;
        return false;
    }

    // 非阻塞发送已带 CRC32C 的原始控制帧（用于 PDF=3 Hotplug ACK、PDF=6/7 XDomain 包）
    bool sendRawPacket(uint8_t pdf, const uint8_t *frameWithCrc, uint16_t len)
    {
        if (!started_ || !frameWithCrc || len < 12u || len > kRing0BufSize || (len & 3u) != 0u) {
            stats_.errors++;
            return false;
        }
        const uint32_t tIdx = txPi_;
        uint8_t *tbuf = bus_.txBuf(tIdx);
        for (uint16_t i = 0; i < len; ++i) tbuf[i] = frameWithCrc[i];
        bus_.cleanCache(tbuf, kRing0BufSize);

        ControlDescriptor *td = bus_.txDesc(tIdx);
        if (!td->prepare(bus_.txBufIova(tIdx), true)) { stats_.errors++; return false; }
        td->bytes[8] = uint8_t(len & 0xFFu);
        td->bytes[9] = uint8_t((uint32_t(pdf & 0x0Fu) << 4) | ((len >> 8) & 0x0Fu));
        td->bytes[10] = uint8_t(0xC0u | (pdf & 0x0Fu)); // IE | RS | SOF=pdf
        bus_.cleanCache(td, sizeof(ControlDescriptor));

        txPi_ = (txPi_ + 1u) % kRing0Depth;
        bus_.nhiWr(kNhiTxRingBase + 0x8u, txPi_ << 16);
        stats_.txCount++;
        stats_.txRawCount++;
        if (pdf == 3u) stats_.txHpAck++;
        else if (pdf == 6u || pdf == 7u) stats_.txXdomain++;
        return true;
    }

    // 主动排空 RX 环上的异步事件包（PDF=5 Hotplug / PDF=6 XDomain Req / PDF=7 XDomain Resp）
    unsigned drainEvents(RxPacket *out, unsigned maxCount, uint32_t waitUs = 0u)
    {
        if (!started_) return 0u;
        const uint32_t stepUs = 1000u;
        const uint32_t maxPolls = (waitUs == 0u) ? 1u : (waitUs + stepUs - 1u) / stepUs;
        unsigned collected = 0u;
        for (uint32_t p = 0; p < maxPolls; ++p) {
            const uint32_t pending = bus_.nhiRd(kNhiIrqPending);
            if (pending) {
                stats_.irqPendingLast = pending;
                bus_.nhiWr(kNhiIrqAck, pending);
            }
            bool gotAny = false;
            for (unsigned burst = 0; burst < kRing0Depth; ++burst) {
                ControlDescriptor *rd = bus_.rxDesc(rxCi_);
                bus_.invCache(rd, sizeof(ControlDescriptor));
                if (!(rd->bytes[10] & 0x20u)) break;
                gotAny = true;
                uint8_t *rbuf = bus_.rxBuf(rxCi_);
                bus_.invCache(rbuf, kRing0BufSize);
                const unsigned len = rd->length();
                const uint8_t pdf = uint8_t(rd->pdf());
                const uint32_t curSlot = rxCi_;
                rxCi_ = (rxCi_ + 1u) % kRing0Depth;
                stats_.rxCount++;

                if (len <= kRing0BufSize) {
                    recordEvent(pdf, rbuf, len);
                    if (out && collected < maxCount) {
                        out[collected].pdf = pdf;
                        out[collected].len = uint16_t(len);
                        for (unsigned i = 0; i < len; ++i) out[collected].data[i] = rbuf[i];
                        ++collected;
                    }
                }

                rd->prepare(bus_.rxBufIova(curSlot), false);
                bus_.cleanCache(rd, sizeof(ControlDescriptor));
                bus_.nhiWr(kNhiRxRingBase + 0x8u, curSlot);
            }
            if (waitUs > 0u && !gotAny) bus_.udelay(stepUs);
        }
        return collected;
    }
};

} // namespace x1e_usb4
